// =============================================================================
// 🎡 MÓDULO CARRETEL v33.0 - DOIS MOTORES INDEPENDENTES + CONEXÃO ESTÁVEL
// =============================================================================

#define FIRMWARE_VERSION "33.0"

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <EEPROM.h>
#include <Preferences.h>
#include <WebServer.h>
#include <Update.h>

// ===== CONFIGURAÇÕES GERAIS =====
const char* OTA_PASS = "maestro123";
const int CHANNEL = 6;

// Variáveis dinâmicas para identidade
String deviceName = "Carretel_Gen";
String otaSSID    = "Maestro_Gen";
String macAddress = "";

// IPs para modo OTA
IPAddress local_IP(192, 168, 4, 5);
IPAddress gateway(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);

// ===== PINAGEM (ESP32-C3 SUPER MINI) - DOIS MOTORES + DOIS BOTÕES =====
// I2C
#define I2C_SDA 3
#define I2C_SCL 4
// MOTOR A (Principal)
#define MOTOR_A_IN1 8
#define MOTOR_A_IN2 7
// MOTOR B (Secundário)
#define MOTOR_B_IN1 6
#define MOTOR_B_IN2 5
// BOTÕES INDEPENDENTES
#define PIN_BTN_A 21  // Controla Motor A
#define PIN_BTN_B 20  // Controla Motor B
#define PIN_LED_BUILTIN -1

// ===== OBJETOS =====
Adafruit_INA219 ina219;
WebServer server(80);
Preferences prefs;

// ===== CALIBRAÇÃO =====
struct CalibrationPoint {
    bool is_set = false;
    float free_run_ma_min = 0.0; float free_run_ma_max = 0.0;
    float stall_ma_min = 0.0; float stall_ma_max = 0.0;
};
const int NUM_CALIBRATION_POINTS = 21;
CalibrationPoint calibrationMap[NUM_CALIBRATION_POINTS];
#define EEPROM_SIZE sizeof(calibrationMap) + 4
#define ADDR_CALIB_MAP 0
#define ADDR_MAGIC_KEY sizeof(calibrationMap)

// ===== ESTADO DO SISTEMA - DOIS MOTORES =====
bool ina219Available = false;

// MOTOR A (Principal)
int motorA_current_pwm = 0;
int motorA_direction = 1;

// MOTOR B (Secundário)
int motorB_current_pwm = 0;
int motorB_direction = 1;

// VARIÁVEIS DE COMPATIBILIDADE
int current_pwm = 0;  // Para compatibilidade com código legado
int direction = 1;    // Para compatibilidade com código legado

// CONTROLE GERAL
bool isOtaMode = false;
unsigned long otaStartTime = 0;
int currentPct = 0;
float currentVoltage = 0.0;

// =============================================================================
// 🔌 SISTEMA DE CONEXÃO ESTÁVEL (v32 - ECONOMIA BATERIA)
// =============================================================================
struct ConnectionHealth {
    unsigned long lastCommandReceived = 0;
    unsigned long lastReconnectAttempt = 0;
    int consecutiveFailures = 0;
    int reconnectCount = 0;
    bool espNowInitialized = false;
    bool isConnected = false;
    unsigned long lastHeartbeatSent = 0;

    // Timeouts CONSERVADORES (economia de bateria)
    static const unsigned long COMMAND_TIMEOUT_MS = 30000;       // 30s sem comando = desconectado
    static const unsigned long RECONNECT_INTERVAL_MS = 10000;    // Reconecta a cada 10s (não 5s)
    static const unsigned long HEALTH_CHECK_INTERVAL_MS = 2000;  // Verifica a cada 2s (não 1s)
    static const int MAX_FAILURES_BEFORE_RESTART = 20;           // 20 falhas (não 10)
} connHealth;

// Protótipo para evitar erros de compilação
void OnDataRecv(const esp_now_recv_info_t * info, const uint8_t *incomingData, int len);

// Callback para status de envio ESP-NOW (ESP32 Core 3.x)
void OnDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) {
        if (connHealth.consecutiveFailures > 0) {
            connHealth.consecutiveFailures = 0;
        }
        if (!connHealth.isConnected) {
            Serial.println("[CONN] ✅ Conexão estabelecida!");
            connHealth.isConnected = true;
        }
    } else {
        connHealth.consecutiveFailures++;
        // Log apenas a cada 5 falhas para não poluir serial
        if (connHealth.consecutiveFailures % 5 == 0) {
            Serial.printf("[CONN] ⚠️ Falhas acumuladas: %d\n", connHealth.consecutiveFailures);
        }
    }
}

// Inicializa ESP-NOW de forma ESTÁVEL
bool initializeEspNow() {
    Serial.println("[ESPNOW] Inicializando...");

    // Para ESP-NOW, NÃO desconectar WiFi - apenas configurar modo STA
    WiFi.mode(WIFI_STA);

    // Aguarda estabilização do rádio
    delay(100);

    // Configura canal ANTES de iniciar ESP-NOW
    esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE);

    // Configura potência MODERADA para economia de bateria
    // 60 = ~15dBm (bom alcance com economia)
    // 84 = 21dBm (máximo, gasta mais bateria)
    esp_wifi_set_max_tx_power(72); // ~18dBm - bom equilíbrio

    // Desinicializa ESP-NOW anterior se existir
    esp_now_deinit();
    delay(50);

    // Inicializa ESP-NOW
    if (esp_now_init() != ESP_OK) {
        Serial.println("[ESPNOW] ❌ Falha na inicialização!");
        return false;
    }

    // Registra callbacks
    esp_now_register_recv_cb(OnDataRecv);
    esp_now_register_send_cb(OnDataSent);

    // Adiciona peer broadcast - IMPORTANTE: channel = 0 para auto-detecção
    esp_now_peer_info_t peerInfo = {};
    memset(&peerInfo, 0, sizeof(peerInfo));
    for (int i = 0; i < 6; i++) peerInfo.peer_addr[i] = 0xFF;
    peerInfo.channel = 0;  // 0 = usa canal atual (importante!)
    peerInfo.encrypt = false;
    peerInfo.ifidx = WIFI_IF_STA;

    // Remove peer antigo se existir (ignora erro)
    esp_now_del_peer(peerInfo.peer_addr);

    esp_err_t addResult = esp_now_add_peer(&peerInfo);
    if (addResult != ESP_OK) {
        Serial.printf("[ESPNOW] ❌ Falha ao adicionar peer: %d\n", addResult);
        return false;
    }

    connHealth.espNowInitialized = true;

    int8_t power;
    esp_wifi_get_max_tx_power(&power);
    Serial.printf("[ESPNOW] ✅ OK! Canal: %d | Potência: %d (%.1fdBm)\n",
                  CHANNEL, power, power * 0.25);

    return true;
}

// Verifica saúde da conexão (CONSERVADOR para bateria)
void checkConnectionHealth() {
    static unsigned long lastHealthCheck = 0;

    unsigned long now = millis();
    if (now - lastHealthCheck < connHealth.HEALTH_CHECK_INTERVAL_MS) {
        return;
    }
    lastHealthCheck = now;

    // Não verifica timeout até receber primeiro comando
    if (connHealth.lastCommandReceived == 0) {
        return;
    }

    unsigned long timeSinceCommand = now - connHealth.lastCommandReceived;

    // Marca como desconectado se timeout
    if (timeSinceCommand > connHealth.COMMAND_TIMEOUT_MS && connHealth.isConnected) {
        Serial.printf("[CONN] ⚠️ Timeout %lus - desconectado\n", timeSinceCommand / 1000);
        connHealth.isConnected = false;
    }

    // Reconecta apenas se:
    // 1. Muitas falhas consecutivas (>5) OU
    // 2. ESP-NOW não inicializado
    bool needsReconnect = (connHealth.consecutiveFailures >= 5) ||
                          (!connHealth.espNowInitialized);

    if (needsReconnect) {
        unsigned long timeSinceReconnect = now - connHealth.lastReconnectAttempt;

        if (timeSinceReconnect > connHealth.RECONNECT_INTERVAL_MS) {
            connHealth.lastReconnectAttempt = now;
            connHealth.reconnectCount++;

            Serial.printf("[CONN] 🔄 Reconexão #%d (falhas: %d)...\n",
                          connHealth.reconnectCount, connHealth.consecutiveFailures);

            if (initializeEspNow()) {
                connHealth.consecutiveFailures = 0;
                sendImmediateHeartbeat();
            }
        }
    }

    // Reinicia apenas em casos EXTREMOS
    if (connHealth.consecutiveFailures >= connHealth.MAX_FAILURES_BEFORE_RESTART) {
        Serial.println("[CONN] 🔴 REINICIANDO após muitas falhas!");
        delay(500);
        ESP.restart();
    }
}

// Envia heartbeat imediato (para reconexão rápida)
void sendImmediateHeartbeat() {
    readBattery();

    StaticJsonDocument<384> doc;
    doc["type"] = "hb";
    doc["name"] = "carretel";
    doc["id"] = deviceName;
    doc["mac"] = macAddress;
    doc["battery_pct"] = currentPct;
    doc["voltage"] = currentVoltage;
    doc["state"] = "reconnecting";
    doc["reconnect_count"] = connHealth.reconnectCount;

    char buf[384];
    serializeJson(doc, buf);
    uint8_t broadcast[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    esp_err_t result = esp_now_send(broadcast, (uint8_t*)buf, strlen(buf));
    Serial.printf("[HB] Heartbeat de reconexão enviado: %s\n",
                  result == ESP_OK ? "OK" : "ERRO");
}

// ===== MÁQUINA DE ESTADO - DOIS MOTORES =====
enum MotorState { STOPPED, MOVING, HOLDING, MANUAL, VISION_CONTROL };
MotorState motorA_state = STOPPED;
MotorState motorB_state = STOPPED;

// Para compatibilidade, mantém variável global (usa motor A)
MotorState motorState = STOPPED;

// ===== VISION MODE - DOIS MOTORES =====
unsigned long lastVisionCommandTime = 0;
const unsigned long VISION_TIMEOUT_MS = 300;

// MOTOR A
int visionA_targetPWM = 0;
int visionA_currentPWM = 0;
bool visionA_isRampingDown = false;
unsigned long visionA_rampDownStartTime = 0;
int visionA_rampDownStartPWM = 0;

// MOTOR B  
int visionB_targetPWM = 0;
int visionB_currentPWM = 0;
bool visionB_isRampingDown = false;
unsigned long visionB_rampDownStartTime = 0;
int visionB_rampDownStartPWM = 0;

const unsigned long VISION_RAMPDOWN_MS = 800;

// Para compatibilidade (usa motor A)
int visionTargetPWM = 0;
int visionCurrentPWM = 0;
bool visionIsRampingDown = false;
unsigned long visionRampDownStartTime = 0;
int visionRampDownStartPWM = 0;

struct VisionConfig {
    float smoothFactor = 0.25;
    int maxAcceleration = 50;
    int minPWMThreshold = 5;
    float responseCurve = 1.0;
    bool protectThinWire = true;
    int maxPWMThinWire = 180;
    uint32_t magicKey = 0xC0FFEE;
};
VisionConfig visionCfg;

// ===== MOVIMENTO AUTOMÁTICO - DOIS MOTORES =====
// MOTOR A
unsigned long moveA_start_time = 0;
unsigned long moveA_duration_ms = 0;
int moveA_target_pwm = 0;
bool moveA_use_ramp_up = true;
bool moveA_use_ramp_down = true;

// MOTOR B
unsigned long moveB_start_time = 0;
unsigned long moveB_duration_ms = 0;
int moveB_target_pwm = 0;
bool moveB_use_ramp_up = true;
bool moveB_use_ramp_down = true;

const int RAMP_TIME_MS = 400;

// Para compatibilidade (usa motor A)
unsigned long move_start_time = 0;
unsigned long move_duration_ms = 0;
int move_target_pwm = 0;
bool use_ramp_up = true;
bool use_ramp_down = true;

// ===== MOVIMENTO MANUAL - DOIS BOTÕES INDEPENDENTES =====
// MOTOR A
unsigned long manualA_press_start_time = 0;
bool btnA_safe_start = false;

// MOTOR B
unsigned long manualB_press_start_time = 0;
bool btnB_safe_start = false;

// CONFIGURAÇÕES GERAIS
const int MANUAL_RAMP_MS = 1000;
const int MANUAL_MAX_PWM = 255;

// Para compatibilidade (remove depois)
unsigned long manual_press_start_time = 0;
bool btns_safe_start = false;

// =============================================================================
// FUNÇÃO DE IDENTIDADE ÚNICA
// =============================================================================
void setupUniqueIdentity() {
    uint8_t mac[6];
    esp_err_t result = esp_efuse_mac_get_default(mac);

    if (result != ESP_OK) {
        WiFi.mode(WIFI_STA);
        String wifiMac = WiFi.macAddress();
        sscanf(wifiMac.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
               &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]);
    }

    char macStr[18];
    sprintf(macStr, "%02X:%02X:%02X:%02X:%02X:%02X",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    macAddress = String(macStr);

    char suffix[5];
    sprintf(suffix, "%02X%02X", mac[4], mac[5]);

    deviceName = "C-" + String(suffix);
    otaSSID = "Maestro_C" + String(suffix);

    Serial.println("========================================");
    Serial.print("MAC Address: "); Serial.println(macAddress);
    Serial.print("Device ID:   "); Serial.println(deviceName);
    Serial.print("OTA SSID:    "); Serial.println(otaSSID);
    Serial.println("========================================");
}

// =============================================================================
// FUNÇÕES AUXILIARES
// =============================================================================
void sendDoneEvent() {
    StaticJsonDocument<128> doc;
    doc["type"] = "evt";
    doc["name"] = "carretel";
    doc["id"] = deviceName;
    JsonObject payload = doc.createNestedObject("payload");
    payload["status"] = "done";
    payload["action_completed"] = true;
    char buf[128];
    serializeJson(doc, buf);

    uint8_t broadcast[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    for(int i = 0; i < 3; i++) {
        esp_err_t result = esp_now_send(broadcast, (uint8_t*)buf, strlen(buf));
        if(result == ESP_OK) break;
        delay(10);
    }
}

void piscarLed(int vezes, int delayMs) {}

// =============================================================================
// PERSISTÊNCIA E MOTOR
// =============================================================================
void saveCalibrationMap() {
    EEPROM.put(ADDR_CALIB_MAP, calibrationMap);
    EEPROM.put(ADDR_MAGIC_KEY, (uint32_t)0xBEEFBABE);
    EEPROM.commit();
}

void loadCalibrationMap() {
    EEPROM.begin(EEPROM_SIZE);
    uint32_t magic_key = 0;
    EEPROM.get(ADDR_MAGIC_KEY, magic_key);
    if (magic_key == 0xBEEFBABE) EEPROM.get(ADDR_CALIB_MAP, calibrationMap);
}

void resetCalibrationMap() {
    for (int i = 0; i < NUM_CALIBRATION_POINTS; i++) calibrationMap[i].is_set = false;
    saveCalibrationMap();
}

void loadVisionConfig() {
    prefs.begin("vision_cfg", true);
    visionCfg.smoothFactor = prefs.getFloat("smooth", 0.25);
    visionCfg.maxAcceleration = prefs.getInt("maxAccel", 50);
    visionCfg.minPWMThreshold = prefs.getInt("minThresh", 5);
    visionCfg.responseCurve = prefs.getFloat("curve", 1.0);
    visionCfg.protectThinWire = prefs.getBool("thinWire", true);
    visionCfg.maxPWMThinWire = prefs.getInt("maxPWM", 180);
    prefs.end();
}

void saveVisionConfig() {
    prefs.begin("vision_cfg", false);
    prefs.putFloat("smooth", visionCfg.smoothFactor);
    prefs.putInt("maxAccel", visionCfg.maxAcceleration);
    prefs.putInt("minThresh", visionCfg.minPWMThreshold);
    prefs.putFloat("curve", visionCfg.responseCurve);
    prefs.putBool("thinWire", visionCfg.protectThinWire);
    prefs.putInt("maxPWM", visionCfg.maxPWMThinWire);
    prefs.end();
}

void resetVisionConfig() {
    visionCfg.smoothFactor = 0.25;
    visionCfg.maxAcceleration = 50;
    visionCfg.minPWMThreshold = 5;
    visionCfg.responseCurve = 1.0;
    visionCfg.protectThinWire = true;
    visionCfg.maxPWMThinWire = 180;
    saveVisionConfig();
}

// =============================================================================
// CONTROLE DE MOTORES INDIVIDUAIS
// =============================================================================

// Define PWM e direção para MOTOR A
void setMotorA_PWM(int pwm) {
    motorA_current_pwm = constrain(pwm, 0, 255);
    if (motorA_direction >= 0) {
        analogWrite(MOTOR_A_IN1, motorA_current_pwm);
        analogWrite(MOTOR_A_IN2, 0);
    } else {
        analogWrite(MOTOR_A_IN1, 0);
        analogWrite(MOTOR_A_IN2, motorA_current_pwm);
    }
}

// Define PWM e direção para MOTOR B
void setMotorB_PWM(int pwm) {
    motorB_current_pwm = constrain(pwm, 0, 255);
    if (motorB_direction >= 0) {
        analogWrite(MOTOR_B_IN1, motorB_current_pwm);
        analogWrite(MOTOR_B_IN2, 0);
    } else {
        analogWrite(MOTOR_B_IN1, 0);
        analogWrite(MOTOR_B_IN2, motorB_current_pwm);
    }
}

// Para a MOTOR A
void stopMotorA() {
    setMotorA_PWM(0);
    if (motorA_state == MOVING) sendDoneEvent();
    motorA_state = STOPPED;
    moveA_duration_ms = 0;
    visionA_targetPWM = 0;
    visionA_currentPWM = 0;
    visionA_isRampingDown = false;
}

// Para o MOTOR B
void stopMotorB() {
    setMotorB_PWM(0);
    if (motorB_state == MOVING) sendDoneEvent();
    motorB_state = STOPPED;
    moveB_duration_ms = 0;
    visionB_targetPWM = 0;
    visionB_currentPWM = 0;
    visionB_isRampingDown = false;
}

// Para ambos os motores
void stopAllMotors() {
    stopMotorA();
    stopMotorB();
    // Atualiza variáveis de compatibilidade
    motorState = STOPPED;
    move_duration_ms = 0;
    visionTargetPWM = 0;
    visionCurrentPWM = 0;
    visionIsRampingDown = false;
}

// FUNÇÃO DE COMPATIBILIDADE (usa Motor A)
void setMotorPWM(int pwm) {
    // Redireciona para Motor A para compatibilidade
    setMotorA_PWM(pwm);
    
    // Mantém variáveis antigas atualizadas
    current_pwm = motorA_current_pwm;
    direction = motorA_direction;
}

void stopMotor() {
    stopMotorA(); // Redireciona para Motor A
    
    // Mantém variáveis de compatibilidade
    motorState = STOPPED;
    move_duration_ms = 0;
    visionTargetPWM = 0;
    visionCurrentPWM = 0;
    visionIsRampingDown = false;
}

// =============================================================================
// VISION MODE
// =============================================================================
// =============================================================================
// VISION MODE - DOIS MOTORES
// =============================================================================

// Atualiza controle Vision para MOTOR A
void updateVisionControlA() {
    if (motorA_state != VISION_CONTROL) return;

    if (millis() - lastVisionCommandTime > VISION_TIMEOUT_MS) {
        if (!visionA_isRampingDown) {
            visionA_isRampingDown = true;
            visionA_rampDownStartTime = millis();
            visionA_rampDownStartPWM = visionA_currentPWM;
        }

        unsigned long elapsedRampDown = millis() - visionA_rampDownStartTime;

        if (elapsedRampDown < VISION_RAMPDOWN_MS) {
            float progress = 1.0 - ((float)elapsedRampDown / VISION_RAMPDOWN_MS);
            visionA_currentPWM = (int)(visionA_rampDownStartPWM * progress);
            visionA_currentPWM = max(visionA_currentPWM, 0);
            setMotorA_PWM(visionA_currentPWM);
        } else {
            stopMotorA();
            visionA_isRampingDown = false;
        }
        return;
    }

    if (visionA_isRampingDown) {
        visionA_isRampingDown = false;
    }

    int targetPWM = visionA_targetPWM;
    if (visionCfg.protectThinWire) {
        targetPWM = min(targetPWM, visionCfg.maxPWMThinWire);
    }

    if (visionCfg.responseCurve != 1.0) {
        float normalized = targetPWM / 255.0;
        normalized = pow(normalized, visionCfg.responseCurve);
        targetPWM = (int)(normalized * 255.0);
    }

    int delta = targetPWM - visionA_currentPWM;
    if (abs(delta) <= visionCfg.minPWMThreshold) return;

    int step = (int)(delta * visionCfg.smoothFactor);

    if (abs(step) > visionCfg.maxAcceleration) {
        step = (step > 0) ? visionCfg.maxAcceleration : -visionCfg.maxAcceleration;
    }

    if (step == 0 && abs(delta) > visionCfg.minPWMThreshold) {
        step = (delta > 0) ? 1 : -1;
    }

    visionA_currentPWM += step;
    visionA_currentPWM = constrain(visionA_currentPWM, 0, 255);
    setMotorA_PWM(visionA_currentPWM);
}

// Atualiza controle Vision para MOTOR B
void updateVisionControlB() {
    if (motorB_state != VISION_CONTROL) return;

    if (millis() - lastVisionCommandTime > VISION_TIMEOUT_MS) {
        if (!visionB_isRampingDown) {
            visionB_isRampingDown = true;
            visionB_rampDownStartTime = millis();
            visionB_rampDownStartPWM = visionB_currentPWM;
        }

        unsigned long elapsedRampDown = millis() - visionB_rampDownStartTime;

        if (elapsedRampDown < VISION_RAMPDOWN_MS) {
            float progress = 1.0 - ((float)elapsedRampDown / VISION_RAMPDOWN_MS);
            visionB_currentPWM = (int)(visionB_rampDownStartPWM * progress);
            visionB_currentPWM = max(visionB_currentPWM, 0);
            setMotorB_PWM(visionB_currentPWM);
        } else {
            stopMotorB();
            visionB_isRampingDown = false;
        }
        return;
    }

    if (visionB_isRampingDown) {
        visionB_isRampingDown = false;
    }

    int targetPWM = visionB_targetPWM;
    if (visionCfg.protectThinWire) {
        targetPWM = min(targetPWM, visionCfg.maxPWMThinWire);
    }

    if (visionCfg.responseCurve != 1.0) {
        float normalized = targetPWM / 255.0;
        normalized = pow(normalized, visionCfg.responseCurve);
        targetPWM = (int)(normalized * 255.0);
    }

    int delta = targetPWM - visionB_currentPWM;
    if (abs(delta) <= visionCfg.minPWMThreshold) return;

    int step = (int)(delta * visionCfg.smoothFactor);

    if (abs(step) > visionCfg.maxAcceleration) {
        step = (step > 0) ? visionCfg.maxAcceleration : -visionCfg.maxAcceleration;
    }

    if (step == 0 && abs(delta) > visionCfg.minPWMThreshold) {
        step = (delta > 0) ? 1 : -1;
    }

    visionB_currentPWM += step;
    visionB_currentPWM = constrain(visionB_currentPWM, 0, 255);
    setMotorB_PWM(visionB_currentPWM);
}

void updateVisionControl() {
    if (motorState != VISION_CONTROL) return;

    if (millis() - lastVisionCommandTime > VISION_TIMEOUT_MS) {
        if (!visionIsRampingDown) {
            visionIsRampingDown = true;
            visionRampDownStartTime = millis();
            visionRampDownStartPWM = visionCurrentPWM;
        }

        unsigned long elapsedRampDown = millis() - visionRampDownStartTime;

        if (elapsedRampDown < VISION_RAMPDOWN_MS) {
            float progress = 1.0 - ((float)elapsedRampDown / VISION_RAMPDOWN_MS);
            visionCurrentPWM = (int)(visionRampDownStartPWM * progress);
            visionCurrentPWM = max(visionCurrentPWM, 0);
            setMotorPWM(visionCurrentPWM);
        } else {
            stopMotor();visionIsRampingDown = false;
        }
        return;
    }

    if (visionIsRampingDown) {
        visionIsRampingDown = false;
    }

    int targetPWM = visionTargetPWM;
    if (visionCfg.protectThinWire) {
        targetPWM = min(targetPWM, visionCfg.maxPWMThinWire);
    }

    if (visionCfg.responseCurve != 1.0) {
        float normalized = targetPWM / 255.0;
        normalized = pow(normalized, visionCfg.responseCurve);
        targetPWM = (int)(normalized * 255.0);
    }

    int delta = targetPWM - visionCurrentPWM;
    if (abs(delta) <= visionCfg.minPWMThreshold) return;

    int step = (int)(delta * visionCfg.smoothFactor);

    if (abs(step) > visionCfg.maxAcceleration) {
        step = (step > 0) ? visionCfg.maxAcceleration : -visionCfg.maxAcceleration;
    }

    if (step == 0 && abs(delta) > visionCfg.minPWMThreshold) {
        step = (delta > 0) ? 1 : -1;
    }

    visionCurrentPWM += step;
    visionCurrentPWM = constrain(visionCurrentPWM, 0, 255);
    setMotorPWM(visionCurrentPWM);
}

// Atualiza movimento automático para MOTOR A
void updateMotorAutoA() {
    if (motorA_state != MOVING) return;

    unsigned long elapsed = millis() - moveA_start_time;

    if (elapsed >= moveA_duration_ms) {
        stopMotorA();
        return;
    }

    int pwm = moveA_target_pwm;

    if (moveA_use_ramp_up && elapsed < RAMP_TIME_MS) {
        float progress = (float)elapsed / RAMP_TIME_MS;
        pwm = (int)(progress * moveA_target_pwm);
    }
    else if (moveA_use_ramp_down && elapsed > (moveA_duration_ms - RAMP_TIME_MS)) {
        unsigned long remaining = moveA_duration_ms - elapsed;
        float progress = (float)remaining / RAMP_TIME_MS;
        pwm = (int)(progress * moveA_target_pwm);
    }

    setMotorA_PWM(pwm);
}

// Atualiza movimento automático para MOTOR B
void updateMotorAutoB() {
    if (motorB_state != MOVING) return;

    unsigned long elapsed = millis() - moveB_start_time;

    if (elapsed >= moveB_duration_ms) {
        stopMotorB();
        return;
    }

    int pwm = moveB_target_pwm;

    if (moveB_use_ramp_up && elapsed < RAMP_TIME_MS) {
        float progress = (float)elapsed / RAMP_TIME_MS;
        pwm = (int)(progress * moveB_target_pwm);
    }
    else if (moveB_use_ramp_down && elapsed > (moveB_duration_ms - RAMP_TIME_MS)) {
        unsigned long remaining = moveB_duration_ms - elapsed;
        float progress = (float)remaining / RAMP_TIME_MS;
        pwm = (int)(progress * moveB_target_pwm);
    }

    setMotorB_PWM(pwm);
}

void updateMotorAuto() {
    if (motorState != MOVING) return;

    unsigned long elapsed = millis() - move_start_time;

    if (elapsed >= move_duration_ms) {
        stopMotor();
        return;
    }

    int pwm = move_target_pwm;

    if (use_ramp_up && elapsed < RAMP_TIME_MS) {
        float progress = (float)elapsed / RAMP_TIME_MS;
        pwm = (int)(progress * move_target_pwm);
    }
    else if (use_ramp_down && elapsed > (move_duration_ms - RAMP_TIME_MS)) {
        unsigned long remaining = move_duration_ms - elapsed;
        float progress = (float)remaining / RAMP_TIME_MS;
        pwm = (int)(progress * move_target_pwm);
    }

    setMotorPWM(pwm);
}

// =============================================================================
// CONTROLE MANUAL - DOIS BOTÕES INDEPENDENTES
// =============================================================================

// Controle manual do MOTOR A via Botão A
void handleManualControlA() {
    if (motorA_state == MOVING || motorA_state == HOLDING || motorA_state == VISION_CONTROL) {
        return;
    }

    bool btnA = !digitalRead(PIN_BTN_A);

    if (!btnA_safe_start) {
        if (!btnA) btnA_safe_start = true;
        return;
    }

    if (btnA) {
        if (motorA_state != MANUAL) {
            motorA_state = MANUAL;
            manualA_press_start_time = millis();
        }

        // Botão A sempre gira Motor A para frente (direção 1)
        motorA_direction = 1;

        unsigned long press_duration = millis() - manualA_press_start_time;
        int target_pwm = (press_duration < MANUAL_RAMP_MS)
                         ? (int)((float)press_duration / MANUAL_RAMP_MS * MANUAL_MAX_PWM)
                         : MANUAL_MAX_PWM;
        
        setMotorA_PWM(target_pwm);
    } else {
        if (motorA_state == MANUAL) {
            stopMotorA();
        }
    }
}

// Controle manual do MOTOR B via Botão B  
void handleManualControlB() {
    if (motorB_state == MOVING || motorB_state == HOLDING || motorB_state == VISION_CONTROL) {
        return;
    }

    bool btnB = !digitalRead(PIN_BTN_B);

    if (!btnB_safe_start) {
        if (!btnB) btnB_safe_start = true;
        return;
    }

    if (btnB) {
        if (motorB_state != MANUAL) {
            motorB_state = MANUAL;
            manualB_press_start_time = millis();
        }

        // Botão B sempre gira Motor B para frente (direção 1)
        motorB_direction = 1;

        unsigned long press_duration = millis() - manualB_press_start_time;
        int target_pwm = (press_duration < MANUAL_RAMP_MS)
                         ? (int)((float)press_duration / MANUAL_RAMP_MS * MANUAL_MAX_PWM)
                         : MANUAL_MAX_PWM;
        
        setMotorB_PWM(target_pwm);
    } else {
        if (motorB_state == MANUAL) {
            stopMotorB();
        }
    }
}

void handleManualControl() {
    // Função de compatibilidade - removida pois agora usa botões independentes
    // Para compatibilidade, não faz nada
    return;
}

void readBattery() {
    if (!ina219Available) return;
    float busvoltage = ina219.getBusVoltage_V();
    currentVoltage = busvoltage;
    int pct = map((int)(busvoltage * 100), 320, 420, 0, 100);
    currentPct = constrain(pct, 0, 100);
}

// =============================================================================
// ESP-NOW CALLBACK
// =============================================================================
void OnDataRecv(const esp_now_recv_info_t * info, const uint8_t *incomingData, int len) {
    // 🔌 ATUALIZA TIMESTAMP DE CONEXÃO
    connHealth.lastCommandReceived = millis();
    connHealth.isConnected = true;
    connHealth.consecutiveFailures = 0;

    String msg = "";
    for (int i = 0; i < len; i++) msg += (char)incomingData[i];

    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, msg);
    if (error) return;

    JsonObject payload;
    String targetFromMsg = "";

    if (doc.containsKey("payload")) {
        payload = doc["payload"];
        if (doc.containsKey("target")) {
            targetFromMsg = doc["target"].as<String>();
        }
    } else {
        payload = doc.as<JsonObject>();
        if (doc.containsKey("target")) {
            targetFromMsg = doc["target"].as<String>();
        }
    }

    if (payload.isNull()) return;

    if (targetFromMsg.length() > 0) {
        String targetLower = targetFromMsg;
        targetLower.toLowerCase();
        String myIdLower = deviceName;
        myIdLower.toLowerCase();

        if (targetLower != "all" && targetLower != myIdLower) {
            return;
        }
    }

    String action = payload["action"] | "";
    Serial.printf("[CMD] %s | Ação: %s\n", deviceName.c_str(), action.c_str());

    // Para comandos manuais, para ambos os motores
    if (motorA_state == MANUAL) stopMotorA();
    if (motorB_state == MANUAL) stopMotorB();
    if (motorState == MANUAL) stopMotor();

    // Detecta qual motor deve ser controlado (padrão: A)
    String motor_id = payload["motor"] | "A";
    bool useMotorA = (motor_id == "A" || motor_id == "a" || motor_id == "");
    bool useMotorB = (motor_id == "B" || motor_id == "b");
    bool useBothMotors = (motor_id == "all" || motor_id == "both");

    if (action == "update_mode") {
        prefs.begin("boot_cfg", false); prefs.putBool("ota_next", true); prefs.end();
        ESP.restart();
    }
    else if (action == "ping") {
        // Responde imediatamente ao ping
        sendImmediateHeartbeat();
    }
    else if (action == "stop") { 
        if (useBothMotors || motor_id == "") {
            stopAllMotors();
        } else if (useMotorA) {
            stopMotorA();
            stopMotor(); // Compatibilidade
        } else if (useMotorB) {
            stopMotorB();
        }
    }
    else if (action == "forward" || action == "backward" || action == "transition_power") {
        int dir = payload["direction"] | 1;
        if (action == "backward") dir = -1;

        unsigned long duration_ms = payload["duration_ms"] | 3000;
        float force_percent = payload["force_percent"] | 50.0;
        if (payload.containsKey("speed")) force_percent = (float)payload["speed"] * 100.0;
        int target_pwm = map((long)force_percent, 0, 100, 0, 255);

        bool ramp_up = payload["use_ramp_up"] | true;
        bool ramp_down = payload["use_ramp_down"] | true;

        if (useBothMotors) {
            // Controla ambos os motores
            motorA_direction = dir;
            moveA_duration_ms = duration_ms;
            moveA_target_pwm = target_pwm;
            moveA_use_ramp_up = ramp_up;
            moveA_use_ramp_down = ramp_down;
            moveA_start_time = millis();
            motorA_state = MOVING;

            motorB_direction = dir;
            moveB_duration_ms = duration_ms;
            moveB_target_pwm = target_pwm;
            moveB_use_ramp_up = ramp_up;
            moveB_use_ramp_down = ramp_down;
            moveB_start_time = millis();
            motorB_state = MOVING;
        }
        else if (useMotorA || motor_id == "") {
            // Motor A (ou compatibilidade)
            motorA_direction = dir;
            moveA_duration_ms = duration_ms;
            moveA_target_pwm = target_pwm;
            moveA_use_ramp_up = ramp_up;
            moveA_use_ramp_down = ramp_down;
            moveA_start_time = millis();
            motorA_state = MOVING;

            // Compatibilidade com código legado
            direction = dir;
            move_duration_ms = duration_ms;
            move_target_pwm = target_pwm;
            use_ramp_up = ramp_up;
            use_ramp_down = ramp_down;
            move_start_time = millis();
            motorState = MOVING;
        }
        else if (useMotorB) {
            // Motor B
            motorB_direction = dir;
            moveB_duration_ms = duration_ms;
            moveB_target_pwm = target_pwm;
            moveB_use_ramp_up = ramp_up;
            moveB_use_ramp_down = ramp_down;
            moveB_start_time = millis();
            motorB_state = MOVING;
        }
    }
    else if (action == "set_raw_power") {
        float power_percent = payload["power"] | 0.0;
        int target_pwm = map((long)power_percent, 0, 100, 0, 255);
        int dir = payload["direction"] | 1;

        if (useBothMotors) {
            // Controla ambos os motores em Vision
            if (motorA_state != VISION_CONTROL) {
                motorA_state = VISION_CONTROL;
                visionA_currentPWM = 0;
                visionA_isRampingDown = false;
            }
            if (motorB_state != VISION_CONTROL) {
                motorB_state = VISION_CONTROL;
                visionB_currentPWM = 0;
                visionB_isRampingDown = false;
            }

            motorA_direction = dir;
            motorB_direction = dir;
            visionA_targetPWM = target_pwm;
            visionB_targetPWM = target_pwm;
        }
        else if (useMotorA || motor_id == "") {
            // Motor A (ou compatibilidade)
            if (motorA_state != VISION_CONTROL) {
                motorA_state = VISION_CONTROL;
                visionA_currentPWM = 0;
                visionA_isRampingDown = false;
            }
            motorA_direction = dir;
            visionA_targetPWM = target_pwm;

            // Compatibilidade
            if (motorState != VISION_CONTROL) {
                motorState = VISION_CONTROL;
                visionCurrentPWM = 0;
                visionIsRampingDown = false;
            }
            direction = dir;
            visionTargetPWM = target_pwm;
        }
        else if (useMotorB) {
            // Motor B
            if (motorB_state != VISION_CONTROL) {
                motorB_state = VISION_CONTROL;
                visionB_currentPWM = 0;
                visionB_isRampingDown = false;
            }
            motorB_direction = dir;
            visionB_targetPWM = target_pwm;
        }

        lastVisionCommandTime = millis();
    }
    else if (action == "reset_calibration") { resetCalibrationMap(); }
    else if (action == "vision_config") {
        bool changed = false;
        if (payload.containsKey("smooth")) {
            visionCfg.smoothFactor = constrain(payload["smooth"].as<float>(), 0.05, 0.8);
            changed = true;
        }
        if (payload.containsKey("maxAccel")) {
            visionCfg.maxAcceleration = constrain(payload["maxAccel"].as<int>(), 5, 100);
            changed = true;
        }
        if (payload.containsKey("minThresh")) {
            visionCfg.minPWMThreshold = constrain(payload["minThresh"].as<int>(), 0, 30);
            changed = true;
        }
        if (payload.containsKey("curve")) {
            visionCfg.responseCurve = constrain(payload["curve"].as<float>(), 0.3, 3.0);
            changed = true;
        }
        if (payload.containsKey("thinWire")) {
            visionCfg.protectThinWire = payload["thinWire"].as<bool>();
            changed = true;
        }
        if (payload.containsKey("maxPWM")) {
            visionCfg.maxPWMThinWire = constrain(payload["maxPWM"].as<int>(), 50, 255);
            changed = true;
        }
        if (changed) saveVisionConfig();
    }
    else if (action == "vision_reset_config") { resetVisionConfig(); }
    else if (action == "vision_get_config") {
        StaticJsonDocument<256> response;
        response["type"] = "vision_config_response";
        response["id"] = deviceName;
        JsonObject cfg = response.createNestedObject("config");
        cfg["smooth"] = visionCfg.smoothFactor;
        cfg["maxAccel"] = visionCfg.maxAcceleration;
        cfg["minThresh"] = visionCfg.minPWMThreshold;
        cfg["curve"] = visionCfg.responseCurve;
        cfg["thinWire"] = visionCfg.protectThinWire;
        cfg["maxPWM"] = visionCfg.maxPWMThinWire;

        char buf[256];
        serializeJson(response, buf);
        uint8_t broadcast[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        esp_now_send(broadcast, (uint8_t*)buf, strlen(buf));
    }
}

// =============================================================================
// SETUP
// =============================================================================
void setup() {
    Serial.begin(115200);

    // Espera estabilização de energia (IMPORTANTE para bateria)
    delay(1000);

    setupUniqueIdentity();

    Serial.println("=========================================");
    Serial.print("=== MÓDULO CARRETEL v33.0 - ");
    Serial.print(deviceName);
    Serial.println(" ===");
    Serial.println("=== DOIS MOTORES + DOIS BOTÕES ===");
    Serial.println("=========================================");

    // Configura pinos dos DOIS MOTORES
    pinMode(MOTOR_A_IN1, OUTPUT);
    pinMode(MOTOR_A_IN2, OUTPUT);
    pinMode(MOTOR_B_IN1, OUTPUT);
    pinMode(MOTOR_B_IN2, OUTPUT);
    
    // Para todos os motores
    stopAllMotors();
    
    // Configura botões independentes
    pinMode(PIN_BTN_A, INPUT_PULLUP);
    pinMode(PIN_BTN_B, INPUT_PULLUP);

    loadCalibrationMap();
    loadVisionConfig();

    Wire.begin(I2C_SDA, I2C_SCL);
    if (ina219.begin(&Wire)) {
        ina219Available = true;
        Serial.println("[INA219] ✅ Sensor de bateria OK");
    } else {
        Serial.println("[INA219] ⚠️ Sensor não encontrado");
    }

    prefs.begin("boot_cfg", false);
    isOtaMode = prefs.getBool("ota_next", false);
    prefs.end();

    if (isOtaMode) {
        // 🔧 FIX: Usar modo Access Point para que o telefone possa se conectar
        // O módulo cria sua própria rede Wi-Fi (ex: "Maestro_C5A")
        // e o telefone se conecta a ela para enviar o firmware
        
        Serial.println("[OTA] ===== MODO OTA ATIVO =====");
        Serial.printf("[OTA] Criando Access Point: %s\n", otaSSID.c_str());
        
        WiFi.mode(WIFI_AP);
        WiFi.softAPConfig(local_IP, gateway, subnet);
        
        // Cria Access Point com o nome único do módulo
        if (!WiFi.softAP(otaSSID.c_str(), OTA_PASS)) {
            Serial.println("[OTA] ❌ Falha ao criar Access Point!");
            prefs.begin("boot_cfg", false);
            prefs.putBool("ota_next", false);
            prefs.end();
            delay(1000);
            ESP.restart();
        }
        
        Serial.println("[OTA] ✅ Access Point criado!");
        Serial.printf("[OTA] SSID: %s\n", otaSSID.c_str());
        Serial.printf("[OTA] Senha: %s\n", OTA_PASS);
        Serial.printf("[OTA] IP: %s\n", WiFi.softAPIP().toString().c_str());
        Serial.println("[OTA] Aguardando upload do firmware em /update ...");

        server.on("/update", HTTP_POST, []() {
            server.send(200, "text/plain", (Update.hasError()) ? "FAIL" : "OK");
            delay(1000);
            prefs.begin("boot_cfg", false);
            prefs.putBool("ota_next", false);
            prefs.end();
            ESP.restart();
        }, []() {
            HTTPUpload& upload = server.upload();
            if (upload.status == UPLOAD_FILE_START) {
                Serial.printf("[OTA] Recebendo: %s\n", upload.filename.c_str());
                if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                    Update.printError(Serial);
                }
            }
            else if (upload.status == UPLOAD_FILE_WRITE) {
                if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
                    Update.printError(Serial);
                }
            }
            else if (upload.status == UPLOAD_FILE_END) {
                if (Update.end(true)) {
                    Serial.printf("[OTA] ✅ Upload OK: %u bytes\n", upload.totalSize);
                } else {
                    Update.printError(Serial);
                }
            }
        });
        
        // Rota para verificar status
        server.on("/", HTTP_GET, []() {
            server.send(200, "text/plain", "Maestro Carretel OTA Ready");
        });

        server.begin();
        otaStartTime = millis();
        Serial.println("[OTA] Modo OTA ativo - aguardando firmware...");
        return;
    }

    // Inicializa ESP-NOW com delay de estabilização
    Serial.println("[SETUP] Iniciando ESP-NOW...");
    delay(200); // Estabiliza rádio antes de iniciar

    if (!initializeEspNow()) {
        Serial.println("[SETUP] ⚠️ ESP-NOW falhou na primeira tentativa");
        delay(500);
        // Segunda tentativa
        if (!initializeEspNow()) {
            Serial.println("[SETUP] ⚠️ ESP-NOW falhou - tentará no loop");
        }
    }

    // Aguarda e envia heartbeat inicial
    delay(300);
    sendImmediateHeartbeat();

    Serial.println("[SETUP] ✅ Sistema pronto!");
}

// =============================================================================
// LOOP
// =============================================================================
void loop() {
    if (isOtaMode) {
        server.handleClient();
        if (millis() - otaStartTime > 300000) ESP.restart();
        return;
    }

    // 🔌 VERIFICA SAÚDE DA CONEXÃO E RECONECTA SE NECESSÁRIO
    checkConnectionHealth();

    // Atualiza controles de motor - DOIS MOTORES
    updateVisionControlA();
    updateVisionControlB();
    updateMotorAutoA();
    updateMotorAutoB();
    
    // Funções de compatibilidade (mantenha por enquanto)
    updateVisionControl();
    updateMotorAuto();
    
    // Controle manual independente para cada motor
    handleManualControlA();
    handleManualControlB();

    // === HEARTBEAT (3 segundos) - DOIS MOTORES ===
    static unsigned long lastHb = 0;
    if (millis() - lastHb > 3000) {
        readBattery();

        StaticJsonDocument<512> doc;
        doc["type"] = "hb";
        doc["name"] = "carretel";
        doc["id"] = deviceName;
        doc["mac"] = macAddress;
        doc["battery_pct"] = currentPct;
        doc["voltage"] = currentVoltage;
        doc["connected"] = connHealth.isConnected;
        doc["reconnects"] = connHealth.reconnectCount;
        doc["firmware"] = FIRMWARE_VERSION;

        // Estado do Motor A
        const char* stateA_str;
        if (motorA_state == MOVING) stateA_str = "moving";
        else if (motorA_state == HOLDING) stateA_str = "holding";
        else if (motorA_state == MANUAL) stateA_str = "manual";
        else if (motorA_state == VISION_CONTROL) stateA_str = "vision";
        else stateA_str = "idle";

        // Estado do Motor B
        const char* stateB_str;
        if (motorB_state == MOVING) stateB_str = "moving";
        else if (motorB_state == HOLDING) stateB_str = "holding";
        else if (motorB_state == MANUAL) stateB_str = "manual";
        else if (motorB_state == VISION_CONTROL) stateB_str = "vision";
        else stateB_str = "idle";

        // Adiciona informações dos dois motores + botões
        JsonObject motors = doc.createNestedObject("motors");
        motors["A"]["state"] = stateA_str;
        motors["A"]["pwm"] = motorA_current_pwm;
        motors["A"]["direction"] = motorA_direction;
        motors["A"]["button"] = !digitalRead(PIN_BTN_A) ? "pressed" : "released";
        motors["B"]["state"] = stateB_str;
        motors["B"]["pwm"] = motorB_current_pwm;
        motors["B"]["direction"] = motorB_direction;
        motors["B"]["button"] = !digitalRead(PIN_BTN_B) ? "pressed" : "released";

        // Estado geral (compatibilidade - usa Motor A)
        const char* stateStr;
        if (motorState == MOVING || motorA_state == MOVING) stateStr = "moving";
        else if (motorState == HOLDING || motorA_state == HOLDING) stateStr = "holding";
        else if (motorState == MANUAL || motorA_state == MANUAL) stateStr = "manual";
        else if (motorState == VISION_CONTROL || motorA_state == VISION_CONTROL) stateStr = "vision";
        else stateStr = "idle";
        doc["state"] = stateStr;

        char buf[512];
        serializeJson(doc, buf);
        uint8_t broadcast[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

        esp_now_send(broadcast, (uint8_t*)buf, strlen(buf));
        connHealth.lastHeartbeatSent = millis();

        Serial.printf("[HB] %s | Bat: %d%% | A:%s(BTN:%s) | B:%s(BTN:%s) | Conectado: %s\n",
                      deviceName.c_str(), currentPct, 
                      stateA_str, !digitalRead(PIN_BTN_A) ? "ON" : "OFF",
                      stateB_str, !digitalRead(PIN_BTN_B) ? "ON" : "OFF",
                      connHealth.isConnected ? "SIM" : "NÃO");

        lastHb = millis();
    }

    delay(5);
}
