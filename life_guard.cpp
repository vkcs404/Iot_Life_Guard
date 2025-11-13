#include <WiFi.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WebServer.h> 
#include "time.h" 
#include "esp_system.h" 
#include "Preferences.h" 

// ------------------------------------
// 1. CONFIGURAÇÕES GERAIS E VARIÁVEIS
// ------------------------------------

const char* ssid = "Iphone VKCS"; 
const char* password = "aichavinho"; 

// Configurações NTP (Tempo)
const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = -3 * 3600; // Fuso de Brasília (GMT-3)
const int   daylightOffset_sec = 0; 

// Pinos
const int ONE_WIRE_BUS = 4;
const int REED_SWITCH_PIN = 23; 
const int BUZZER_PIN = 22;

// Configurações Buzzer
const int BUZZER_FREQ = 1000; 

// Limites de Temperatura (em Celsius)
const float TEMP_HIGH_THRESHOLD = 8.0;
const float TEMP_LOW_THRESHOLD = 2.0;

// Variáveis de Estado e Alarme
int reedState = HIGH; 
float tempC = -999.0; 
int alarmHour = 8;    
int alarmMinute = 0;
bool isAlarmDue = false; 
bool isTempHigh = false;
bool isTempLow = false;

// Variáveis de Supressão do Alarme (Para evitar re-trigger no mesmo minuto)
int lastAlarmHour = -1;
int lastAlarmMinute = -1;

// Objeto Preferences
Preferences preferences;

// Timers (Todos baseados em millis(), garantindo não-bloqueio)
unsigned long lastMinuteCheck = 0; 
const long checkInterval = 1000; 
unsigned long lastLoopReport = 0; 
const long reportInterval = 5000; 
unsigned long lastTempReadTime = 0; 
const long tempReadInterval = 60000; // 1 minuto

// Inicializa componentes
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);
WebServer server(80); 

// ------------------------------------
// MÁQUINA DE ESTADOS DO SETUP (NÃO-BLOQUEANTE)
// ------------------------------------
enum SetupState {
  SETUP_LOAD_PREFS, 
  SETUP_NTP_SYNC,
  SETUP_WIFI_CONNECT,
  SETUP_SERVER_START, 
  SETUP_COMPLETED
};

SetupState currentSetupState = SETUP_LOAD_PREFS; 
unsigned long lastAttemptTime = 0;
const long attemptInterval = 1000; 
int attempts = 0;
const int maxAttempts = 30; 


// ------------------------------------
// 2. BUFFER E LOG DE DEBUG (CHAR VETOR)
// ------------------------------------

const int LOG_BUFFER_SIZE = 1500; 
char debugLog[LOG_BUFFER_SIZE] = ""; 
const int MAX_LOG_LINES = 20; 

// Variáveis de Logging de Eventos
char lastResetTime[25] = "Aguardando Sincronia...";
char lastConnectionLossTime[25] = "N/A (Online)"; // String que armazena o status/timestamp
const char* INITIAL_LOSS_STRING = "N/A (Online)"; // Constante para fácil comparação

// Variável para registrar o millis() exato da perda.
unsigned long timeOfLossMillis = 0; 

// Histórico de Temperatura para o Gráfico
const int TEMP_HISTORY_SIZE = 60; 
float tempHistory[TEMP_HISTORY_SIZE];
int tempHistoryIndex = 0; 


/**
 * @brief Adiciona uma mensagem com timestamp ao buffer de debug.
 */
void appendDebugLog(const char* message) {
  struct tm timeinfo;
  char timeStr[20];
  
  // Tenta obter o tempo real. Se falhar (sem NTP), usa millis().
  if (getLocalTime(&timeinfo, 0)) { 
    strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &timeinfo);
  } else {
    sprintf(timeStr, "[%lu ms]", millis()); 
  }

  char newLine[256];
  snprintf(newLine, sizeof(newLine), "[%s] %s\n", timeStr, message);

  String currentLog = debugLog;
  int lineCount = 0;
  for (int i = 0; i < currentLog.length(); i++) {
    if (currentLog.charAt(i) == '\n') {
      lineCount++;
    }
  }

  while (lineCount >= MAX_LOG_LINES) {
    int firstNewline = currentLog.indexOf('\n');
    if (firstNewline != -1) {
      currentLog = currentLog.substring(firstNewline + 1);
      lineCount--;
    } else {
      currentLog = ""; 
      break;
    }
  }

  currentLog += newLine;
  
  strncpy(debugLog, currentLog.c_str(), LOG_BUFFER_SIZE - 1);
  debugLog[LOG_BUFFER_SIZE - 1] = '\0'; 

  Serial.print(newLine);
}


// ------------------------------------
// 3. FUNÇÕES DE BUZZER E MEDIÇÃO
// ------------------------------------

void startBuzzer() {
  tone(BUZZER_PIN, BUZZER_FREQ); 
}

void stopBuzzer() {
  noTone(BUZZER_PIN); 
}

void readTemperature() {
  sensors.requestTemperatures(); 
  tempC = sensors.getTempCByIndex(0);
}

void storeTemperature(float temp) {
  if (temp != DEVICE_DISCONNECTED_C) {
    tempHistory[tempHistoryIndex] = temp;
  } else {
    tempHistory[tempHistoryIndex] = -999.0; 
  }
  tempHistoryIndex = (tempHistoryIndex + 1) % TEMP_HISTORY_SIZE;
}

void checkTemperatureAlarms() {
  static bool lastIsTempHigh = false;
  static bool lastIsTempLow = false;

  if (tempC == DEVICE_DISCONNECTED_C) {
    isTempHigh = false;
    isTempLow = false;
    return;
  }
  
  if (tempC > TEMP_HIGH_THRESHOLD) {
    isTempHigh = true;
    isTempLow = false;
    if (!lastIsTempHigh) {
      char msg[100];
      snprintf(msg, sizeof(msg), "ALERTA TEMPERATURA! MUITO ALTA: %.2f C (Limite: %.1f C)", tempC, TEMP_HIGH_THRESHOLD);
      appendDebugLog(msg);
    }
  } 
  else if (tempC < TEMP_LOW_THRESHOLD) {
    isTempHigh = false;
    isTempLow = true;
    if (!lastIsTempLow) {
      char msg[100];
      snprintf(msg, sizeof(msg), "ALERTA TEMPERATURA! MUITO BAIXA: %.2f C (Limite: %.1f C)", tempC, TEMP_LOW_THRESHOLD);
      appendDebugLog(msg);
    }
  } else {
    isTempHigh = false;
    isTempLow = false;
  }

  lastIsTempHigh = isTempHigh;
  lastIsTempLow = isTempLow;
}

// ------------------------------------
// 4. FUNÇÕES DE PERSISTÊNCIA (PREFERENCES)
// ------------------------------------

void loadAlarmTime() {
    preferences.begin("med_box", true); 
    alarmHour = preferences.getUInt("alarm_h", 8); 
    alarmMinute = preferences.getUInt("alarm_m", 0); 
    preferences.end();
    
    char msg[100];
    snprintf(msg, sizeof(msg), "Horario de alarme carregado: %02d:%02d", alarmHour, alarmMinute);
    appendDebugLog(msg);
}

void saveAlarmTime() {
    preferences.begin("med_box", false); 
    preferences.putUInt("alarm_h", alarmHour);
    preferences.putUInt("alarm_m", alarmMinute);
    preferences.end();
}


// ------------------------------------
// 5. FUNÇÕES DE LOG DE EVENTOS E STATUS
// ------------------------------------

/**
 * @brief Salva o tempo do reset APÓS o NTP sincronizar.
 */
void saveResetTime() {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 0)) {
    char resetTimeBuffer[25];
    strftime(resetTimeBuffer, sizeof(resetTimeBuffer), "%Y-%m-%d %H:%M:%S", &timeinfo);
        
    esp_reset_reason_t reason = esp_reset_reason();
    String reasonStr;
    if (reason == ESP_RST_POWERON) reasonStr = "POWER ON (Inicializacao)";
    else if (reason == ESP_RST_SW) reasonStr = "Software (Reset por Codigo)";
    else if (reason == ESP_RST_WDT) reasonStr = "Watchdog (Travamento)";
    else reasonStr = "Outra Razao/Desconhecida";

    char resetLogMsg[100];
    snprintf(resetLogMsg, sizeof(resetLogMsg), "Reset Detectado! Razao: %s", reasonStr.c_str());
    appendDebugLog(resetLogMsg);
    
    strncpy(lastResetTime, resetTimeBuffer, sizeof(lastResetTime) - 1);
  }
}

/**
 * @brief Monitora o status da conexão, registra a perda e calcula o tempo real de perda.
 */
void checkConnectionStatus() {
  static bool wasConnected = false;
  
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasConnected) {
      
      // *** LÓGICA DE CÁLCULO DO TEMPO REAL DA PERDA (Ao reconectar) ***
      if (timeOfLossMillis > 0) {
          unsigned long lossDurationMillis = millis() - timeOfLossMillis;
          long secondsLost = lossDurationMillis / 1000;
          long minutesLost = secondsLost / 60;
          
          char lossLogMsg[150];
          snprintf(lossLogMsg, sizeof(lossLogMsg), 
                   "WiFi Reconectado. Offline por ~%ld min (%ld segundos).", 
                   minutesLost, secondsLost);
          appendDebugLog(lossLogMsg);
          
          // 1. Obter o tempo atual do sistema (NTP sincronizado)
          time_t now = time(nullptr);
          
          // 2. Calcular o tempo exato da perda (Tempo Atual - Duracao Offline)
          time_t lossTime = now - (lossDurationMillis / 1000); 
          
          // 3. Formatar a hora da perda
          struct tm timeinfo;
          localtime_r(&lossTime, &timeinfo);
          char lossTimeBuffer[25];
          strftime(lossTimeBuffer, sizeof(lossTimeBuffer), "%Y-%m-%d %H:%M:%S", &timeinfo);
          
          // 4. Salvar o TIMESTAMP e resetar o contador
          strncpy(lastConnectionLossTime, lossTimeBuffer, sizeof(lastConnectionLossTime) - 1);
          timeOfLossMillis = 0; 
          
      } else {
        // Primeira conexão ou reconexão limpa.
        appendDebugLog("WiFi Reconectado.");
      }
    }
    wasConnected = true;
    
  } else {
    // *** LÓGICA DE REGISTRO DA PERDA (Ao perder a conexão) ***
    if (wasConnected) {
      appendDebugLog("WiFi Perdido.");
      timeOfLossMillis = millis(); // Registra o millis() da perda
      wasConnected = false;
    }
    
    // Tenta reconectar periodicamente
    if (millis() % 10000 < 50) { 
        WiFi.reconnect();
    }
    
    // Atualiza a mensagem na web para "Offline" com o contador de segundos.
    if (timeOfLossMillis > 0) {
        unsigned long offlineDuration = millis() - timeOfLossMillis;
        long secondsOffline = offlineDuration / 1000;
        
        char statusMsg[50];
        // Exibe "Offline: X seg" enquanto o cálculo não for concluído.
        snprintf(statusMsg, sizeof(statusMsg), "Offline: %ld seg", secondsOffline);
        strncpy(lastConnectionLossTime, statusMsg, sizeof(lastConnectionLossTime) - 1);
    }
  }
}

// ------------------------------------
// 6. ROTEAMENTO E INTERFACE WEB
// ------------------------------------

void handleSetTime() {
  if (server.hasArg("time")) {
    String timeArg = server.arg("time"); // Formato HH:MM
    int newHour = timeArg.substring(0, 2).toInt();
    int newMinute = timeArg.substring(3).toInt();

    if (newHour >= 0 && newHour <= 23 && newMinute >= 0 && newMinute <= 59) {
      alarmHour = newHour;
      alarmMinute = newMinute;
      
      saveAlarmTime(); 
      
      lastAlarmHour = -1;
      lastAlarmMinute = -1;

      char msg[100];
      snprintf(msg, sizeof(msg), "Novo horario de alarme definido para: %02d:%02d", alarmHour, alarmMinute);
      appendDebugLog(msg);
      
      server.sendHeader("Location", "/");
      server.send(302, "text/plain", "OK"); 
      return;
    }
  }
  if (server.hasArg("h") && server.hasArg("m")) {
      // (código de fallback - mantido para compatibilidade, mas o primário é "time")
  }

  server.send(400, "text/plain", "Parametros invalidos.");
}

void handleRoot() {
  struct tm timeinfo;
  char timeStr[20] = "XX:XX:XX"; 

  if (getLocalTime(&timeinfo, 0)) {
    strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &timeinfo);
  } 
  
  String magnetStatus;
  String alarmStatus;
  String alarmColor;
  
  if (isAlarmDue) {
    magnetStatus = "MEDICACAO NO LUGAR";
    alarmStatus = "HORA DO REMEDIO! (TIRAR PARA PARAR)";
    alarmColor = "red";
  } else {
    if (reedState == LOW) {
        magnetStatus = "MEDICACAO GUARDADA (IMA PERTO / LOW)";
    } else {
        magnetStatus = "MEDICACAO FORA DO LUGAR (IMA LONGE / HIGH)";
    }
    alarmStatus = "OK";
    alarmColor = "green";
  }

  // 1. Prepara o JSON do Histórico de Temperatura para o JS
  String tempHistoryJSON = "[";
  int start = (tempHistoryIndex % TEMP_HISTORY_SIZE);
  for (int i = 0; i < TEMP_HISTORY_SIZE; i++) {
    int index = (start + i) % TEMP_HISTORY_SIZE;
    String tempValue = (tempHistory[index] < -900.0) ? "null" : String(tempHistory[index], 2);
    tempHistoryJSON += tempValue;
    if (i < TEMP_HISTORY_SIZE - 1) {
      tempHistoryJSON += ",";
    }
  }
  tempHistoryJSON += "]";

  // Prepara o valor inicial do seletor de tempo no formato HH:MM
  char alarmTimeValue[6];
  sprintf(alarmTimeValue, "%02d:%02d", alarmHour, alarmMinute);


  // 2. Status de Alerta de Temperatura
  String tempAlertStatus;
  String tempAlertColor = "#6b7280";
  if (isTempHigh) {
    tempAlertStatus = "ALTA DEMAIS!";
    tempAlertColor = "orange";
  } else if (isTempLow) {
    tempAlertStatus = "BAIXA DEMAIS!";
    tempAlertColor = "orange";
  } else {
    tempAlertStatus = "OK";
  }

  // 3. Monta a página HTML
  String html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <meta http-equiv="refresh" content="5"> 
  <meta charset="UTF-8"> <title>IoT Medicine Box - CPS</title>
  <style>
    body { font-family: 'Inter', Arial, sans-serif; text-align: center; margin: 0; padding-top: 20px; background-color: #f0f4f8; }
    .container { max-width: 600px; margin: auto; padding: 20px; background-color: #fff; border-radius: 12px; box-shadow: 0 8px 16px rgba(0,0,0,0.15); }
    h1 { color: #1e3a8a; margin-bottom: 5px; }
    h2 { color: #3b82f6; font-size: 1.1em; border-bottom: 2px solid #eff6ff; padding-bottom: 5px; margin-top: 20px; }
    .data-box { margin: 10px 0; padding: 12px; border-radius: 8px; font-size: 1.1em; text-align: left; }
    .status-display { margin-bottom: 15px; font-size: 1.1em; font-weight: bold; background-color: #e0f2fe; padding: 10px; border-radius: 8px; }
    .time-form { padding: 15px; border: 1px dashed #bfdbfe; border-radius: 8px; margin-top: 15px; background-color: #f7f9fc; }
    .temp { background-color: #ecfdf5; color: #065f46; border: 1px solid #a7f3d0; }
    .magnet { background-color: #fff7ed; color: #b45309; border: 1px solid #fbd38d; }
    .alarm { background-color: %ALARM_COLOR%; color: white; font-weight: bold; font-size: 1.2em; text-align: center; }
    input[type="time"], input[type="submit"] { padding: 8px; margin: 5px; border-radius: 6px; border: 1px solid #9ca3af; width: 45%; box-sizing: border-box; font-size: 1em; }
    input[type="submit"] { background-color: #3b82f6; color: white; cursor: pointer; width: 95%; transition: background-color 0.3s; }
    input[type="submit"]:hover { background-color: #2563eb; }
    textarea { width: 100%; height: 150px; padding: 10px; border-radius: 6px; border: 1px solid #d1d5db; resize: none; font-family: monospace; font-size: 0.8em; background-color: #1f2937; color: #34d399; }
    .temp-alert-box { margin-top: 10px; padding: 8px; border-radius: 4px; font-weight: bold; color: white; background-color: %TEMP_ALERT_COLOR%; text-align: center; }

    #tempGraph { border: 1px solid #ccc; background: #fff; border-radius: 8px; margin-top: 10px; }

  </style>
</head>
<body>
  <div class="container">
    <h1><span style="color: #3b82f6;"></span> Life Guard</h1>

    <div class="status-display">
        HORA ATUAL: <span id="current-time">%CURRENT_TIME%</span>
    </div>
    
    <div class="data-box alarm" style="background-color: %ALARM_COLOR%; ">
      ALARME GERAL: %ALARM_STATUS%
    </div>
    
    <h2>Status do Sistema</h2>
    <div class="data-box magnet">
      <strong>SENSOR MAGNÉTICO:</strong><br>
      %MAGNET_STATUS%
    </div>

    <div class="data-box temp">
      <strong>TEMPERATURA (DS18B20):</strong> %TEMP_C% °C
      <div class="temp-alert-box" style="background-color: %TEMP_ALERT_COLOR%;">
        ALERTA TEMP: %TEMP_ALERT_STATUS%
      </div>
    </div>
    
    <h2>Gráfico de Temperatura (Últimos %HISTORY_SIZE% min)</h2>
    <canvas id="tempGraph" width="560" height="200"></canvas>

    <h2>Logs e Diagnóstico</h2>
    <p style="font-size: 0.9em; text-align: left; margin-bottom: 5px;">
        Último Reset: <strong>%LAST_RESET_TIME%</strong><br>
        Última Perda de Conexão: <strong>%LAST_LOSS_TIME%</strong>
    </p>

    <textarea id="debug-log" readonly>%DEBUG_LOG%</textarea>

    <h2>Configurar Horário do Alarme</h2>
    <div class="time-form">
        <form action="/settime" method="GET">
            <label for="time">Horário Agendado:</label>
            <input type="time" id="time" name="time" value="%ALARM_TIME_VALUE%" required><br>
            <input type="submit" value="Salvar Horário">
        </form>
        <p style="font-size: 0.9em; margin-top: 10px;">Horário Atual: <strong>%ALARM_TIME_VALUE%</strong></p>
    </div>

    <p style="font-size: 0.8em; color: #777; margin-top: 15px;">A página atualiza automaticamente a cada 5s.</p>
  </div>
  
  <script>
    // Gráfico de Temperatura (Canvas)
    function drawGraph(data) {
        const canvas = document.getElementById('tempGraph');
        if (!canvas) return;

        const ctx = canvas.getContext('2d');
        const W = canvas.width;
        const H = canvas.height;

        ctx.clearRect(0, 0, W, H);
        ctx.fillStyle = '#fff';
        ctx.fillRect(0, 0, W, H);

        const validData = data.filter(val => val !== null);
        
        if (validData.length === 0) {
            ctx.fillStyle = '#6b7280';
            ctx.textAlign = 'center';
            ctx.font = '16px Arial';
            ctx.fillText('Nenhum dado de temperatura disponível.', W / 2, H / 2);
            return;
        }

        // Definir limites de temperatura
        const tempLowThreshold = %TEMP_LOW_THRESHOLD%;
        const tempHighThreshold = %TEMP_HIGH_THRESHOLD%;
        
        // Se houver dados, defina o intervalo do gráfico
        let minTemp = Math.floor(Math.min(...validData) / 5) * 5;
        let maxTemp = Math.ceil(Math.max(...validData) / 5) * 5;

        // Garantir que os limites de alarme estejam visíveis
        minTemp = Math.min(minTemp, tempLowThreshold - 5);
        maxTemp = Math.max(maxTemp, tempHighThreshold + 5);

        const tempRange = maxTemp - minTemp;

        // Limites para visualização
        const PADDING = 20;
        const GRAPH_H = H - 2 * PADDING;
        const GRAPH_W = W - 2 * PADDING;
        const pointWidth = GRAPH_W / (data.length - 1);

        // Função de normalização para converter temperatura em posição Y na tela
        const normalizeY = (temp) => H - PADDING - (temp - minTemp) / tempRange * GRAPH_H;

        // Desenhar Eixos e Grades
        ctx.strokeStyle = '#e5e7eb';
        ctx.lineWidth = 1;
        ctx.beginPath();
        // Eixo X
        ctx.moveTo(PADDING, H - PADDING);
        ctx.lineTo(W - PADDING, H - PADDING);
        // Eixo Y
        ctx.moveTo(PADDING, PADDING);
        ctx.lineTo(PADDING, H - PADDING);
        ctx.stroke();

        ctx.fillStyle = '#4b5563';
        ctx.font = '10px Arial';
        ctx.textAlign = 'right';

        // Linhas de Alerta (Temperatura Alta e Baixa)
        ctx.setLineDash([5, 5]);
        
        // Linha Alta
        const yHigh = normalizeY(tempHighThreshold);
        ctx.strokeStyle = '#f87171'; // Vermelho
        ctx.beginPath();
        ctx.moveTo(PADDING, yHigh);
        ctx.lineTo(W - PADDING, yHigh);
        ctx.stroke();
        ctx.fillText('Lim. Alto (' + tempHighThreshold + '°C)', W - PADDING + 5, yHigh + 3);

        // Linha Baixa
        const yLow = normalizeY(tempLowThreshold);
        ctx.strokeStyle = '#60a5fa'; // Azul
        ctx.beginPath();
        ctx.moveTo(PADDING, yLow);
        ctx.lineTo(W - PADDING, yLow);
        ctx.stroke();
        ctx.fillText('Lim. Baixo (' + tempLowThreshold + '°C)', W - PADDING + 5, yLow + 3);
        
        ctx.setLineDash([]); // Reset dashed line

        // Linhas de Grade e Rótulos Y (a cada 5 graus)
        for (let t = minTemp; t <= maxTemp; t += 5) {
            const y = normalizeY(t);
            ctx.strokeStyle = '#f3f4f6';
            ctx.beginPath();
            ctx.moveTo(PADDING, y);
            ctx.lineTo(W - PADDING, y);
            ctx.stroke();
            
            ctx.fillStyle = '#4b5563';
            ctx.fillText(t + '°C', PADDING - 5, y + 3);
        }
        
        // Desenhar Linha (Dados de Temperatura)
        ctx.strokeStyle = '#3b82f6';
        ctx.lineWidth = 2;
        ctx.beginPath();

        let firstPoint = true;
        
        data.forEach((temp, i) => {
            if (temp !== null) {
                const y = normalizeY(temp);
                const x = PADDING + i * pointWidth; 

                if (firstPoint) {
                    ctx.moveTo(x, y);
                    firstPoint = false;
                } else {
                    ctx.lineTo(x, y);
                }
            } else {
                // Se houver um 'null' (leitura falha), a linha é quebrada
                firstPoint = true;
            }
        });
        ctx.stroke();

        // Desenhar Pontos
        ctx.fillStyle = '#1e3a8a';
        data.forEach((temp, i) => {
            if (temp !== null) {
                const y = normalizeY(temp);
                const x = PADDING + i * pointWidth;
                ctx.beginPath();
                ctx.arc(x, y, 3, 0, Math.PI * 2);
                ctx.fill();
            }
        });
    }

    // Passa os dados do Arduino para o JavaScript
    const tempHistoryData = %TEMP_HISTORY_JSON%;
    drawGraph(tempHistoryData);
    
    // Rola o log de debug para o final
    const logArea = document.getElementById('debug-log');
    logArea.scrollTop = logArea.scrollHeight;
  </script>
</body>
</html>
)rawliteral";

  // Prepara o valor inicial do seletor de tempo no formato HH:MM (para a string que substitui %ALARM_TIME_VALUE%)
  char alarmTimeValueStr[6];
  sprintf(alarmTimeValueStr, "%02d:%02d", alarmHour, alarmMinute);
  
  String tempC_str = (tempC != DEVICE_DISCONNECTED_C) ? String(tempC, 2) : "ERRO";
  
  // Condição para a string de status na web
  String lastLossDisplay = lastConnectionLossTime;
  
  // *** CORREÇÃO FINAL PARA A EXIBIÇÃO NA WEB ***
  // Se está conectado E não há perda pendente (timeOfLossMillis == 0)
  // E o lastConnectionLossTime não é um timestamp (ou seja, ainda é o valor inicial),
  // exibe "N/A (Online)". Caso contrário, exibe o conteúdo calculado.
  if (WiFi.status() == WL_CONNECTED && timeOfLossMillis == 0) {
      // Se a string contiver 'Offline' (veio de uma perda calculada) ou 'YYYY',
      // o valor será exibido. Apenas se for exatamente a string inicial, mostramos "Online".
      if (strcmp(lastConnectionLossTime, INITIAL_LOSS_STRING) == 0) {
          lastLossDisplay = "N/A (Online)";
      } else {
          // A string já tem o timestamp calculado da última perda (ex: 2025-11-12 10:30:00).
          // Se fosse para resetar, o log ficaria confuso.
          // Mantemos o timestamp da última perda calculada.
          lastLossDisplay = lastConnectionLossTime; 
      }
  } 

  // Substituições Dinâmicas
  html.replace("%CURRENT_TIME%", timeStr);
  html.replace("%ALARM_TIME_VALUE%", alarmTimeValueStr); 
  
  html.replace("%MAGNET_STATUS%", magnetStatus);
  html.replace("%ALARM_STATUS%", alarmStatus);
  html.replace("%ALARM_COLOR%", alarmColor);
  
  html.replace("%TEMP_C%", tempC_str);
  html.replace("%TEMP_ALERT_STATUS%", tempAlertStatus);
  html.replace("%TEMP_ALERT_COLOR%", tempAlertColor);
  
  // Variáveis para o JS
  html.replace("%TEMP_LOW_THRESHOLD%", String(TEMP_LOW_THRESHOLD, 1));
  html.replace("%TEMP_HIGH_THRESHOLD%", String(TEMP_HIGH_THRESHOLD, 1));


  html.replace("%LAST_RESET_TIME%", lastResetTime);
  // Usa o substituto correto na string HTML
  html.replace("%LAST_LOSS_TIME%", lastLossDisplay); 
  
  html.replace("%DEBUG_LOG%", debugLog);
  html.replace("%TEMP_HISTORY_JSON%", tempHistoryJSON);
  html.replace("%HISTORY_SIZE%", String(TEMP_HISTORY_SIZE));
  
  server.send(200, "text/html", html);
}


// ------------------------------------
// 7. SETUP (NÃO-BLOQUEANTE)
// ------------------------------------

void setup() {
  Serial.begin(115200);
  
  // 1. CONFIGURAÇÃO DOS PINOS E SENSORES
  pinMode(REED_SWITCH_PIN, INPUT_PULLUP); 
  pinMode(BUZZER_PIN, OUTPUT);
  sensors.begin();
  
  // 2. INICIA CONFIGURAÇÃO NTP/WIFI
  appendDebugLog("Sincronizando relogio via NTP (Setup Nao-Bloqueante)...");
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  lastAttemptTime = millis(); 
  
  // Inicializa a conexão Wi-Fi (a espera será feita no loop)
  appendDebugLog("Iniciando conexao Wi-Fi...");
  WiFi.begin(ssid, password);
}

// ------------------------------------
// 8. LOOP (NÃO-BLOQUEANTE)
// ------------------------------------

void loop() {
  
  // *** MÁQUINA DE ESTADOS DO SETUP (NÃO-BLOQUEANTE) ***
  if (currentSetupState != SETUP_COMPLETED) {
    if (millis() - lastAttemptTime >= attemptInterval) {
      lastAttemptTime = millis();
      attempts++;

      struct tm timeinfo;

      switch (currentSetupState) {
        
        case SETUP_LOAD_PREFS: 
            loadAlarmTime();
            currentSetupState = SETUP_NTP_SYNC;
            break;
            
        case SETUP_NTP_SYNC:
          // AQUI: Tenta sincronizar. Se conseguir, SALVA O TEMPO DO RESET.
          if (getLocalTime(&timeinfo, 0)) {
            appendDebugLog("Sincronia NTP bem-sucedida.");
            saveResetTime(); 
            currentSetupState = SETUP_WIFI_CONNECT; 
            attempts = 0; 
          } else if (attempts > maxAttempts / 2) {
            appendDebugLog("[AVISO] NTP lento. Tentando Wi-Fi.");
            currentSetupState = SETUP_WIFI_CONNECT;
            attempts = 0; 
          }
          break;

        case SETUP_WIFI_CONNECT:
          if (WiFi.status() == WL_CONNECTED) {
            char ipMsg[100];
            snprintf(ipMsg, sizeof(ipMsg), "Conectado. IP: %s", WiFi.localIP().toString().c_str());
            appendDebugLog(ipMsg);
            currentSetupState = SETUP_SERVER_START; 
            attempts = 0;
          } else if (attempts > maxAttempts) {
            appendDebugLog("[ERRO] Falha ao conectar ao Wi-Fi apos 30s. Continuando offline.");
            currentSetupState = SETUP_SERVER_START; 
          }
          break;
          
        case SETUP_SERVER_START:
            server.on("/", handleRoot); 
            server.on("/settime", handleSetTime); 
            server.begin(); 
            appendDebugLog("Web Server iniciado na porta 80.");
            currentSetupState = SETUP_COMPLETED; 
            appendDebugLog("--- SISTEMA DE MONITORAMENTO INICIADO ---");
            break;
            
        case SETUP_COMPLETED:
          break;
      }
    }
    
    return; 
  }

  // *** LÓGICA PRINCIPAL (SÓ RODA APÓS SETUP_COMPLETED) ***

  server.handleClient(); 

  // Lógica de Conexão (Para atualizar o log de perda)
  checkConnectionStatus();

  // 1. LEITURA DE TEMPERATURA E BUFFERS (A cada 1 minuto)
  if (millis() - lastTempReadTime >= tempReadInterval) {
    readTemperature();
    checkTemperatureAlarms();
    storeTemperature(tempC);
    lastTempReadTime = millis();
    char tempLogMsg[50];
    snprintf(tempLogMsg, sizeof(tempLogMsg), "Temperatura lida: %.2f C", tempC);
    appendDebugLog(tempLogMsg);
  }


  // 2. LÓGICA DE TEMPO E DISPARO DO ALARME (A cada 1 segundo)
  if (millis() - lastMinuteCheck >= checkInterval) {
    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 0)) {
      int currentHour = timeinfo.tm_hour;
      int currentMinute = timeinfo.tm_min;

      // Condição de Agendamento
      bool isScheduledTime = (currentHour == alarmHour && currentMinute == alarmMinute);
      
      // Condição de Supressão: Se a hora/minuto atual for igual ao último disparo registrado.
      bool alreadyTriggeredThisTime = (currentHour == lastAlarmHour && currentMinute == lastAlarmMinute);

      // DISPARO: Se for a hora agendada E o alarme não estiver ativo E ainda não foi disparado nesta hora/minuto
      if (isScheduledTime && !isAlarmDue && !alreadyTriggeredThisTime) {
        isAlarmDue = true;
        appendDebugLog(">>> ALARME ATIVADO: HORA DO REMEDIO <<<");
        
        // Marca o tempo de disparo para suprimir novos triggers no mesmo minuto.
        lastAlarmHour = currentHour;
        lastAlarmMinute = currentMinute;
      }
      
      // RESET DO SUPRESSOR: Se a hora agendada já passou e a supressão estava ativa, resete-a.
      if (!isScheduledTime && alreadyTriggeredThisTime) {
          lastAlarmHour = -1;
          lastAlarmMinute = -1;
      }
    }
    lastMinuteCheck = millis();
  }

  // 3. LÓGICA DO BUZZER, REED SWITCH
  
  reedState = digitalRead(REED_SWITCH_PIN); 

  if (isAlarmDue) {
    startBuzzer(); 
    
    // Condição de Silêncio: Usuário tirou a medicação (ímã longe = HIGH).
    if (reedState == HIGH) {
      isAlarmDue = false;
      stopBuzzer();
      appendDebugLog("--- ALARME DESATIVADO: Medicacao Retirada ---");
    }
  } else {
    stopBuzzer(); 
  }

  // 4. IMPRESSÃO DE DIAGNÓSTICO NO LOG
  if (millis() - lastLoopReport >= reportInterval) {
    lastLoopReport = millis();
  }
}
