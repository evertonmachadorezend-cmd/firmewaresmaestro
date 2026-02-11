// ════════════════════════════════════════════════════════════════════════════
// MAESTRO CONTROLADOR - V27.17 (OTA ROBUSTO + MELHORIAS CONEXÃO + ANTI-SPAM)
// COMPATIBILIDADE: Board Manager 3.3.4+
// HARDWARE: Motor no Pino 4 | Botões Salvando | Wi-Fi Canal 6 Fixo
// NOVIDADES:
//   - OTA via AsyncWebServer (rota /update) com proteção de loop
//   - Feedback LED durante upload OTA (piscar rápido)
//   - Rota /firmware-version para consulta remota
//   - Versão reportada em /modules e WebSocket connect
//   - Sistema inteligente de vibração - Não vibra em comandos contínuos
//   - Callback de envio ESP-NOW para detectar falhas
//   - Potência de transmissão máxima
//   - Monitoramento de status de módulos melhorado
// ════════════════════════════════════════════════════════════════════════════

#define FIRMWARE_VERSION "27.17"

#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <map>
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <DNSServer.h> // <--- BIBLIOTECA PARA SEGURAR O WINDOWS
#include <Update.h>    // 🔧 FIX: Biblioteca para OTA

// --- FIX BROWNOUT ---
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// --- CONFIGURAÇÕES WI-FI ---
const char* SSID_AP = "Maestro";
const char* PASS_AP = "maestro123";
const int AP_CHANNEL = 6;
IPAddress local_IP(192,168,4,1);
IPAddress gateway(192,168,4,1);
IPAddress subnet(255,255,255,0);

// --- HARDWARE ---
const int PIN_GO = 32;
const int PIN_1 = 33;
const int PIN_2 = 25;
const int PIN_3 = 26;
const int LED_STATUS = 2;

// --- MOTOR VIBRAÇÃO (PINO 4) ---
const int PIN_MOTOR = 4;
const int PWM_FREQ = 5000;
const int PWM_RES = 8;
unsigned long motorTurnOffTime = 0;

// --- SENSOR INA219 ---
Adafruit_INA219 ina219;
float currentVoltage = 0.0;
float currentMA = 0.0;       // Corrente em mA (positiva = carregando)
int currentPct = 0;
bool isCharging = false;     // Detecta se está conectado ao carregador
unsigned long lastBatteryRead = 0;

// --- SERVIDORES ---
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
DNSServer dnsServer; // <--- OBJETO DNS
Preferences preferences;

// --- VARIÁVEIS GERAIS ---
unsigned long lastBlinkTime = 0;
bool ledState = LOW;

// --- CONFIGURAÇÕES ---
bool cfgVibBtn = true;
bool cfgVibGo = true;
bool cfgVibAck = true;
bool cfgVibDelay = true;

// --- FILTRO DE VIBRAÇÃO CONTÍNUA (ANTI-SPAM VISION) ---
unsigned long lastContinuousCommandTime = 0;
String lastContinuousTarget = "";
bool isContinuousMode = false;
const unsigned long CONTINUOUS_TIMEOUT = 300; // 300ms sem comando = considera parado

bool cfgHotPotatoActive = false;
int cfgHotPotatoSens = 50;
int cfgHotPotatoMaxVib = 255;
int cfgHotPotatoPulseFreq = 50;

float smoothedRssi = -100.0;
unsigned long lastHpReportTime = 0;
unsigned long lastHpPacketTime = 0;

// --- ESTRUTURAS ---
struct ModuleInfo {
    String type;
    String uniqueName;
    uint8_t mac[6];
    unsigned long lastSeen;
    int battery;
    String firmware;
};
std::map<String, ModuleInfo> knownModules;

typedef struct struct_message_hp {
    char msgType[4];
} struct_message_hp;

struct ButtonConfig {
    bool active;
    String targetName;
    String payload;
    int delayMs;
    bool isMomentary;
    bool isPressed;
};
ButtonConfig buttons[4];

int lastState[4] = {HIGH, HIGH, HIGH, HIGH};
unsigned long lastPressTime[4] = {0,0,0,0};

// --- MONITORAMENTO ESP-NOW ---
int espNowSendSuccess = 0;
int espNowSendFail = 0;
unsigned long lastEspNowStats = 0;

// --- OTA UPDATE ---
bool otaInProgress = false;
size_t otaContentLength = 0;
unsigned long lastOtaLedToggle = 0;
bool otaLedState = false;

// =============================================================================
// PROTÓTIPOS
// =============================================================================
void vibrarMotor(int intensidade, int duracaoMs);
void checkMotor();
void notifyAppButtonPress(int index);
void notifyAppModuleUpdate();
void forwardModuleEventToApp(String moduleName, JsonObject payload);
void checkConnections();
void lerBateria();
void handleWebSocketMessage(void *arg, uint8_t *data, size_t len);
void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len);
void processHotPotatoSignal(int rssi);
bool peerExists(const uint8_t* mac);
void addPeerIfNeeded(const uint8_t* mac);
void sendToMac(const uint8_t* targetMac, String jsonString);
void routeMessage(String target, String fullJson, bool suppressVibration = false);

// SINTAXE ESP32 3.X
void OnDataRecv(const esp_now_recv_info_t * info, const uint8_t *data, int len);
void OnDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status);

void triggerButtonPress(int index);
void triggerButtonRelease(int index);
void checkButton(int pin, int index);
String getUniqueSuffix(const uint8_t* mac);
void piscarSucesso();
void cleanupDeadModules();

String getUniqueSuffix(const uint8_t* mac) {
    char buf[3];
    snprintf(buf, sizeof(buf), "%02X", mac[5]);
    return String(buf);
}

void piscarSucesso() {
    for(int i=0; i<3; i++) {
        digitalWrite(LED_STATUS, LOW); delay(80);
        digitalWrite(LED_STATUS, HIGH); delay(80);
    }
}

// --- MOTOR ---
void vibrarMotor(int intensidade, int duracaoMs) {
    if (intensidade > 255) intensidade = 255;
    if (intensidade < 0) intensidade = 0;

    ledcWrite(PIN_MOTOR, intensidade);

    if (duracaoMs > 0) {
        motorTurnOffTime = millis() + duracaoMs;
    } else {
        motorTurnOffTime = 0;
    }
}

void checkMotor() {
    if (motorTurnOffTime > 0 && millis() > motorTurnOffTime) {
        ledcWrite(PIN_MOTOR, 0);
        motorTurnOffTime = 0;
    }
}

// --- WS ---
void notifyAppButtonPress(int index) {
    char msg[64];
    sprintf(msg, "{\"event\":\"button_press\",\"index\":%d}", index);
    ws.textAll(msg);
}

void notifyAppModuleUpdate() {
    ws.textAll("{\"event\":\"module_update\"}");
}

void forwardModuleEventToApp(String moduleName, JsonObject payload) {
    DynamicJsonDocument doc(512);
    doc["event"] = "module_event";
    doc["module"] = moduleName;
    doc["data"] = payload;
    String jsonStr; serializeJson(doc, jsonStr);
    ws.textAll(jsonStr);
}

// --- BATATA QUENTE ---
void processHotPotatoSignal(int rawRssi) {
    if (!cfgHotPotatoActive) return;
    lastHpPacketTime = millis();

    if (smoothedRssi < -99.0) smoothedRssi = rawRssi;
    else smoothedRssi = (smoothedRssi * 0.7) + (rawRssi * 0.3);

    int sensitivityShift = map(cfgHotPotatoSens, 0, 100, -20, 20);
    int effectiveRssi = (int)smoothedRssi + sensitivityShift;

    int pulses = 0;
    if (effectiveRssi >= -45)       pulses = 6;
    else if (effectiveRssi >= -55)  pulses = 5;
    else if (effectiveRssi >= -65)  pulses = 4;
    else if (effectiveRssi >= -75)  pulses = 3;
    else if (effectiveRssi >= -85)  pulses = 2;
    else if (effectiveRssi >= -95)  pulses = 1;
    else pulses = 0;

    if (pulses == 0) return;

    int cycleDuration = map(cfgHotPotatoPulseFreq, 0, 100, 2500, 800);
    unsigned long timeInCycle = millis() % cycleDuration;
    int pulseOn = 90;
    int pulseOff = 110;
    int pulseSlot = pulseOn + pulseOff;

    if (pulses >= 6) { vibrarMotor(cfgHotPotatoMaxVib, 150); return; }

    int totalTimeForPulses = pulses * pulseSlot;
    if (totalTimeForPulses > cycleDuration) totalTimeForPulses = cycleDuration;

    if (timeInCycle < totalTimeForPulses) {
        int timeInSlot = timeInCycle % pulseSlot;
        if (timeInSlot < pulseOn) { vibrarMotor(cfgHotPotatoMaxVib, 100); }
    }

    if (millis() - lastHpReportTime > 200) {
        String msg = "{\"event\":\"hp_update\",\"rssi\":" + String((int)smoothedRssi) + "}";
        ws.textAll(msg);
        lastHpReportTime = millis();
    }
}

// --- ESP NOW ---
bool peerExists(const uint8_t* mac) { return esp_now_is_peer_exist(mac); }

void addPeerIfNeeded(const uint8_t* mac) {
    if (!peerExists(mac)) {
        esp_now_peer_info_t newPeer = {};
        memcpy(newPeer.peer_addr, mac, 6);
        newPeer.channel = AP_CHANNEL;
        newPeer.encrypt = false;
        newPeer.ifidx = WIFI_IF_AP;
        esp_now_add_peer(&newPeer);
    }
}

void sendToMac(const uint8_t* targetMac, String jsonString) {
    addPeerIfNeeded(targetMac);
    esp_now_send(targetMac, (uint8_t*)jsonString.c_str(), jsonString.length());
}

// Callback para status de envio ESP-NOW (ESP32 Core 3.x)
void OnDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) {
        espNowSendSuccess++;
    } else {
        espNowSendFail++;
        Serial.println("[ESP-NOW] ⚠️ Falha no envio");
    }

    // Log estatísticas a cada 100 envios
    if ((espNowSendSuccess + espNowSendFail) % 100 == 0) {
        Serial.printf("[ESP-NOW] Stats: %d OK, %d FAIL\n", espNowSendSuccess, espNowSendFail);
    }
}

void routeMessage(String target, String fullJson, bool suppressVibration) {
    // Normaliza target para minúsculas (consistência com IDs armazenados)
    target.toLowerCase();

    Serial.println("[ROUTE] " + target);
    digitalWrite(LED_STATUS, LOW);
    bool sent = false;

    // === SISTEMA ANTI-SPAM DE VIBRAÇÃO (MAESTRO VISION) ===
    bool shouldVibrate = false;
    unsigned long now = millis();

    // Parse JSON para detectar tipo de comando
    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, fullJson);

    bool isContinuousCommand = false;
    if (!error && doc.containsKey("payload")) {
        JsonObject payload = doc["payload"];

        // Detecta comandos de potência contínua (Vision, Volume, etc)
        if (payload.containsKey("power") ||
            payload.containsKey("volume") ||
            payload.containsKey("speed") ||
            payload.containsKey("intensity")) {
            isContinuousCommand = true;
        }

        // Detecta comando de parada (sempre vibra)
        if (payload.containsKey("action") &&
            payload["action"].as<String>() == "stop") {
            isContinuousCommand = false; // Força vibração de parada
        }
    }

    // Lógica de vibração inteligente
    if (isContinuousCommand) {
        // COMANDO CONTÍNUO (Vision, Volume, etc)
        if (!isContinuousMode || target != lastContinuousTarget) {
            // INÍCIO de novo controle contínuo
            shouldVibrate = true;
            isContinuousMode = true;
            Serial.println("[VIB] Início controle contínuo");
        } else {
            // MEIO do controle (NÃO VIBRA)
            shouldVibrate = false;
        }
        lastContinuousCommandTime = now;
        lastContinuousTarget = target;
    } else {
        // COMANDO DISCRETO (Botões, Stop, etc) - SEMPRE VIBRA
        shouldVibrate = true;

        // Se estava em modo contínuo, marca fim
        if (isContinuousMode) {
            Serial.println("[VIB] Fim controle contínuo");
        }
        isContinuousMode = false;
        lastContinuousTarget = "";
    }

    // Envia mensagem
    if (target == "all") {
        uint8_t br[]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        sendToMac(br, fullJson);
        sent = true;
    }
    else if (knownModules.count(target)) {
        sendToMac(knownModules[target].mac, fullJson);
        sent = true;
    }
    else {
        uint8_t br[]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        sendToMac(br, fullJson);
        sent = true;
    }

    // Aplica vibração inteligente
    if (sent && !suppressVibration && cfgVibGo && shouldVibrate) {
        vibrarMotor(255, 150);
    }

    delay(10);
    digitalWrite(LED_STATUS, HIGH);
}

// CALLBACK ESP-NOW (Recepção de dados dos módulos)
void OnDataRecv(const esp_now_recv_info_t * info, const uint8_t *data, int len) {
    // Verifica se é mensagem Hot Potato (struct binária)
    if (len == sizeof(struct_message_hp)) {
        struct_message_hp incoming;
        memcpy(&incoming, data, sizeof(incoming));
        if (strcmp(incoming.msgType, "HOT") == 0) {
            processHotPotatoSignal(info->rx_ctrl->rssi);
            return;
        }
    }

    // Converte dados para String JSON
    String msg = "";
    for(int i=0; i<len; i++) msg += (char)data[i];

    // Registra peer automaticamente
    addPeerIfNeeded(info->src_addr);

    // Parse JSON
    StaticJsonDocument<512> doc;
    DeserializationError error = deserializeJson(doc, msg);

    if(error) {
        Serial.printf("[ESP-NOW] Erro JSON: %s\n", error.c_str());
        return;
    }

    String typeRaw = doc["name"].as<String>();
    String msgType = doc["type"];

    // Sistema de ID único: prefere campo "id", senão cria com sufixo MAC
    // IMPORTANTE: Normaliza para minúsculas para consistência com o App
    String uniqueID;
    if (doc.containsKey("id") && doc["id"].as<String>().length() > 0) {
        uniqueID = doc["id"].as<String>(); // ID moderno (ex: "C-A1B2")
    } else {
        uniqueID = typeRaw + "_" + getUniqueSuffix(info->src_addr); // Legado
    }
    uniqueID.toLowerCase(); // Normaliza para minúsculas

    // Log do MAC de origem para debug
    char macStr[18];
    sprintf(macStr, "%02X:%02X:%02X:%02X:%02X:%02X",
            info->src_addr[0], info->src_addr[1], info->src_addr[2],
            info->src_addr[3], info->src_addr[4], info->src_addr[5]);

    // === HEARTBEAT (HB) ===
    if(msgType == "hb") {
        bool isNew = (knownModules.find(uniqueID) == knownModules.end());

        ModuleInfo infoMod;
        infoMod.type = typeRaw;
        infoMod.uniqueName = uniqueID;
        memcpy(infoMod.mac, info->src_addr, 6);
        infoMod.lastSeen = millis();
        infoMod.battery = doc["battery_pct"] | 0;
        infoMod.firmware = doc["firmware"] | "";

        knownModules[uniqueID] = infoMod;

        // Envia PONG de volta ao módulo (confirmação de recepção)
        String pong = "{\"target\":\"" + uniqueID + "\",\"payload\":{\"action\":\"pong\"}}";
        sendToMac(info->src_addr, pong);

        if (isNew) {
            Serial.println("========================================");
            Serial.printf("[NOVO MÓDULO] ID: %s\n", uniqueID.c_str());
            Serial.printf("             Tipo: %s\n", typeRaw.c_str());
            Serial.printf("             MAC: %s\n", macStr);
            Serial.printf("             Bateria: %d%%\n", infoMod.battery);
            Serial.printf("             Total módulos: %d\n", knownModules.size());
            Serial.println("========================================");
            notifyAppModuleUpdate();
            vibrarMotor(255, 600); // Feedback tátil de novo módulo
        } else {
            // Atualização de módulo existente (a cada 10 heartbeats para não poluir)
            static int hbCount = 0;
            if (++hbCount % 10 == 0) {
                Serial.printf("[HB] %s | MAC: %s | Bat: %d%% | Módulos: %d\n",
                              uniqueID.c_str(), macStr, infoMod.battery, knownModules.size());
            }
        }
    }
    // === EVENTO (EVT) ===
    else if (msgType == "evt") {
        if (knownModules.count(uniqueID)) {
            knownModules[uniqueID].lastSeen = millis();
        }
        Serial.printf("[EVT] De: %s | MAC: %s\n", uniqueID.c_str(), macStr);
        forwardModuleEventToApp(uniqueID, doc["payload"]);
        if (cfgVibAck) vibrarMotor(200, 200);
    }
    else {
        Serial.printf("[ESP-NOW] Tipo desconhecido: %s de %s\n", msgType.c_str(), macStr);
    }
}

// --- BOTÕES ---
void triggerButtonPress(int index) {
    Serial.printf("[BTN] %d PRESS\n", index);
    notifyAppButtonPress(index);

    if (buttons[index].active) {
        if (cfgVibBtn) vibrarMotor(200, 100);

        int totalDelay = buttons[index].delayMs;
        if (totalDelay < 0) totalDelay = 0;
        bool hasDelay = (totalDelay > 1);

        if (hasDelay) {
            unsigned long startTime = millis();
            bool v3=false, v2=false, v1=false;
            while (millis() - startTime < totalDelay) {
                checkMotor();
                if (cfgVibDelay) {
                    long remaining = totalDelay - (millis() - startTime);
                    if (!v3 && remaining <= 3000 && remaining > 2000) { vibrarMotor(150, 100); v3=true; }
                    if (!v2 && remaining <= 2000 && remaining > 1000) { vibrarMotor(150, 100); v2=true; }
                    if (!v1 && remaining <= 1000 && remaining > 0)    { vibrarMotor(150, 100); v1=true; }
                }
                delay(5);
            }
        }

        StaticJsonDocument<512> doc; doc["target"] = buttons[index].targetName;
        StaticJsonDocument<256> payloadDoc;
        if (!deserializeJson(payloadDoc, buttons[index].payload)) doc["payload"] = payloadDoc.as<JsonObject>();
        else doc.createNestedObject("payload");
        String fullJson; serializeJson(doc, fullJson);

        routeMessage(buttons[index].targetName, fullJson, !hasDelay);
        buttons[index].isPressed = true;

    } else {
        if (cfgVibBtn) {
            vibrarMotor(80, 50);
            unsigned long t = millis();
            while(millis() - t < 150) { checkMotor(); delay(5); }
            vibrarMotor(80, 50);
        }
    }
}

void triggerButtonRelease(int index) {
    if (buttons[index].active && buttons[index].isMomentary && buttons[index].isPressed) {
        StaticJsonDocument<256> doc; doc["target"] = buttons[index].targetName;
        JsonObject p = doc.createNestedObject("payload"); p["action"] = "stop";
        String fullJson; serializeJson(doc, fullJson);
        routeMessage(buttons[index].targetName, fullJson, true);
        buttons[index].isPressed = false;
    }
}

void checkButton(int pin, int index) {
    int reading = digitalRead(pin);
    if (reading == LOW && lastState[index] == HIGH) {
        if (millis() - lastPressTime[index] > 50) { triggerButtonPress(index); lastPressTime[index] = millis(); }
    }
    else if (reading == HIGH && lastState[index] == LOW) {
        if (millis() - lastPressTime[index] > 50) { triggerButtonRelease(index); }
    }
    lastState[index] = reading;
}

void checkConnections() {
    if (millis() - lastBlinkTime > 1000) { lastBlinkTime = millis(); ledState = !ledState; digitalWrite(LED_STATUS, ledState); }
}

void lerBateria() {
    if (millis() - lastBatteryRead > 5000) {
        lastBatteryRead = millis();
        float busvoltage = ina219.getBusVoltage_V();
        float current_mA = ina219.getCurrent_mA();
        int pct = map((int)(busvoltage * 100), 320, 420, 0, 100);
        if(pct < 0) pct = 0; if(pct > 100) pct = 100;
        currentPct = pct;
        currentVoltage = busvoltage;
        currentMA = current_mA;

        // Detecta carregamento: corrente positiva indica carga entrando
        // Threshold de 50mA para evitar falsos positivos por ruído
        bool wasCharging = isCharging;
        isCharging = (current_mA > 50.0);

        // Log mudança de estado
        if (isCharging != wasCharging) {
            if (isCharging) {
                Serial.printf("[BAT] ⚡ Carregando! V=%.2fV I=%.1fmA (%d%%)\n", busvoltage, current_mA, pct);
                ws.textAll("{\"event\":\"charging_start\",\"battery_pct\":" + String(pct) + "}");
            } else {
                Serial.printf("[BAT] 🔋 Na bateria. V=%.2fV (%d%%)\n", busvoltage, pct);
                ws.textAll("{\"event\":\"charging_stop\",\"battery_pct\":" + String(pct) + "}");
            }
        }
    }
}

void cleanupDeadModules() {
    unsigned long now = millis();
    bool listChanged = false;
    for (auto it = knownModules.begin(); it != knownModules.end(); ) {
        // Remove módulos inativos por mais de 15 segundos (5 heartbeats perdidos)
        if (now - it->second.lastSeen > 15000) {
            Serial.printf("[CLEANUP] Removendo módulo inativo: %s\n", it->first.c_str());
            it = knownModules.erase(it);
            listChanged = true;
        } else {
            ++it;
        }
    }
    if (listChanged) {
        notifyAppModuleUpdate();
        Serial.printf("[STATUS] Módulos ativos: %d\n", knownModules.size());
    }
}

void handleWebSocketMessage(void *arg, uint8_t *data, size_t len) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
        data[len] = 0; Serial.printf("[WS] Recv: %s\n", (char*)data);
    }
}

void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
    switch (type) {
        case WS_EVT_CONNECT: {
            String connMsg = "{\"event\":\"connected\",\"msg\":\"Maestro Ready\",\"version\":\"";
            connMsg += FIRMWARE_VERSION;
            connMsg += "\",\"type\":\"controlador\"}";
            client->text(connMsg);
            break;
        }
        case WS_EVT_DATA: handleWebSocketMessage(arg, data, len); break;
        default: break;
    }
}

// =============================================================================
// SETUP - CORRIGIDO PARA ESTABILIDADE MÁXIMA
// =============================================================================
void setup() {
    WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

    Serial.begin(115200);
    delay(1000);
    Serial.printf("\n\n=== MAESTRO CONTROLADOR v%s (SEM OLED) ===\n", FIRMWARE_VERSION);

    Wire.begin(21, 22);

    pinMode(PIN_MOTOR, OUTPUT);
    digitalWrite(PIN_MOTOR, LOW);

    if(!ledcAttach(PIN_MOTOR, PWM_FREQ, PWM_RES)) {
        Serial.println("ERRO PWM");
    }
    ledcWrite(PIN_MOTOR, 0);

    if (!ina219.begin()) Serial.println("ERRO: INA219");

    pinMode(LED_STATUS, OUTPUT); digitalWrite(LED_STATUS, LOW);
    pinMode(PIN_GO, INPUT_PULLUP); pinMode(PIN_1, INPUT_PULLUP);
    pinMode(PIN_2, INPUT_PULLUP); pinMode(PIN_3, INPUT_PULLUP);

    // --- CONFIGURAÇÃO WI-FI PARA WINDOWS NÃO DERRUBAR ---
    WiFi.mode(WIFI_AP_STA);
    esp_wifi_set_ps(WIFI_PS_NONE); // Energia Máxima
    WiFi.setTxPower(WIFI_POWER_19_5dBm); // Potência Máxima

    WiFi.softAPConfig(local_IP, gateway, subnet);

    esp_wifi_set_promiscuous(true);
    esp_wifi_set_channel(AP_CHANNEL, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);

    WiFi.softAP(SSID_AP, PASS_AP, AP_CHANNEL, 0, 4);
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);

    Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());

    // --- DNS SERVER PARA "ENGANAR" O WINDOWS ---
    // Redireciona qualquer pergunta (ex: msftconnecttest.com) para o IP do Maestro
    // Isso evita que o Windows ache que a rede está "morta"
    dnsServer.start(53, "*", local_IP);

    // Inicia ESP-NOW
    if (esp_now_init() != ESP_OK) { Serial.println("Erro ESP-NOW"); ESP.restart(); }
    esp_now_register_recv_cb(OnDataRecv);
    esp_now_register_send_cb(OnDataSent);

    // Peer broadcast - IMPORTANTE: channel = 0 para funcionar com módulos
    esp_now_peer_info_t peerInfo = {};
    memset(&peerInfo, 0, sizeof(peerInfo));
    uint8_t br[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    memcpy(peerInfo.peer_addr, br, 6);
    peerInfo.channel = 0;  // 0 = usa canal atual (CORRIGIDO!)
    peerInfo.encrypt = false;
    peerInfo.ifidx = WIFI_IF_AP;
    esp_now_add_peer(&peerInfo);

    Serial.println("[ESP-NOW] ✅ Inicializado com canal auto-detect");

    // PREFERÊNCIAS E BOTÕES
    preferences.begin("maestro_cfg", false);
    cfgVibBtn = preferences.getBool("v_btn", true);
    cfgVibGo = preferences.getBool("v_go", true);
    cfgVibAck = preferences.getBool("v_ack", true);
    cfgVibDelay = preferences.getBool("v_del", true);
    cfgHotPotatoActive = preferences.getBool("hp_act", false);
    cfgHotPotatoSens = preferences.getInt("hp_sens", 50);
    cfgHotPotatoMaxVib = preferences.getInt("hp_vib", 255);
    cfgHotPotatoPulseFreq = preferences.getInt("hp_freq", 50);

    for(int i=0; i<4; i++) {
        String pfx = "b" + String(i) + "_";
        buttons[i].active = preferences.getBool((pfx + "act").c_str(), false);
        buttons[i].targetName = preferences.getString((pfx + "tgt").c_str(), "");
        buttons[i].payload = preferences.getString((pfx + "pay").c_str(), "{}");
        buttons[i].delayMs = preferences.getInt((pfx + "del").c_str(), 0);
        buttons[i].isMomentary = false;
        buttons[i].isPressed = false;
        if (buttons[i].active) Serial.printf("Botao %d loaded\n", i);
    }
    preferences.end();

    // ROTAS
    server.on("/ping", HTTP_GET, [](AsyncWebServerRequest *r){ r->send(200,"text/plain","pong"); });

    // ======== FIRMWARE VERSION ROUTE ========
    server.on("/firmware-version", HTTP_GET, [](AsyncWebServerRequest *r){
        DynamicJsonDocument doc(256);
        doc["version"] = FIRMWARE_VERSION;
        doc["type"] = "controlador";
        doc["hardware"] = "sem_oled";
        doc["ota_ready"] = !otaInProgress;
        String s; serializeJson(doc, s);
        r->send(200, "application/json", s);
    });

    // ======== OTA UPDATE ROUTE ========
    // Permite atualização do firmware do Maestro Controlador diretamente
    // O app envia POST multipart para /update com o arquivo .bin
    server.on("/update", HTTP_POST, 
        // Callback de finalização
        [](AsyncWebServerRequest *request){
            otaInProgress = false;
            bool hasError = Update.hasError();
            AsyncWebServerResponse *response = request->beginResponse(200, "text/plain", hasError ? "FAIL" : "OK");
            response->addHeader("Connection", "close");
            request->send(response);
            
            if (!hasError) {
                Serial.println("[OTA] ✅ Atualização concluída! Reiniciando...");
                ws.textAll("{\"event\":\"ota_success\"}");
                // Feedback visual: LED fixo + vibração de sucesso
                digitalWrite(LED_STATUS, LOW);
                vibrarMotor(255, 500);
                delay(1000);
                ESP.restart();
            } else {
                Serial.println("[OTA] ❌ Atualização falhou!");
                ws.textAll("{\"event\":\"ota_fail\"}");
                // Feedback visual: piscar erro (3 flashes longos)
                for (int i = 0; i < 3; i++) {
                    digitalWrite(LED_STATUS, LOW); delay(300);
                    digitalWrite(LED_STATUS, HIGH); delay(300);
                }
                vibrarMotor(100, 200);
            }
        },
        // Callback de upload (recebe chunks do arquivo)
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final){
            if (!index) {
                // Início do upload
                otaInProgress = true;
                ledcWrite(PIN_MOTOR, 0); // Desliga motor imediatamente
                motorTurnOffTime = 0;
                Serial.printf("[OTA] Iniciando upload: %s\n", filename.c_str());
                ws.textAll("{\"event\":\"ota_start\"}");
                
                // Tenta obter tamanho do arquivo do header
                if (request->hasHeader("Content-Length")) {
                    otaContentLength = request->header("Content-Length").toInt();
                    Serial.printf("[OTA] Tamanho esperado: %u bytes\n", otaContentLength);
                }
                
                if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                    Update.printError(Serial);
                    return;
                }
            }
            
            // Escreve chunk
            if (len) {
                if (Update.write(data, len) != len) {
                    Update.printError(Serial);
                }
            }
            
            // Finalização
            if (final) {
                if (Update.end(true)) {
                    Serial.printf("[OTA] ✅ Upload completo: %u bytes\n", index + len);
                } else {
                    Update.printError(Serial);
                }
            }
        }
    );

    // Rota "Captive Portal" genérica para Android/Windows
    server.onNotFound([](AsyncWebServerRequest *request) {
        request->send(200, "text/html", "<h1>Maestro Connected</h1><p>System Online.</p>");
    });

    server.on("/modules", HTTP_GET, [](AsyncWebServerRequest *r){
        DynamicJsonDocument doc(4096); doc["status"]="ok"; doc["count"] = knownModules.size();
        JsonArray arr=doc.createNestedArray("modules");

        // Maestro (self)
        JsonObject self=arr.createNestedObject();
        self["module"]="maestro";
        self["ip"]=WiFi.softAPIP().toString();
        self["battery_pct"]=currentPct;
        self["voltage"]=currentVoltage;
        self["current_mA"]=currentMA;
        self["charging"]=isCharging;
        self["version"]=FIRMWARE_VERSION;
        self["type"]="controlador";
        self["ota_ready"]=!otaInProgress;

        // Módulos descobertos
        for (auto const& [key, val] : knownModules) {
            JsonObject m=arr.createNestedObject();
            m["module"]=val.uniqueName;
            m["type"]=val.type;
            m["battery_pct"]=val.battery;

            // MAC Address para debug
            char macStr[18];
            sprintf(macStr, "%02X:%02X:%02X:%02X:%02X:%02X",
                    val.mac[0], val.mac[1], val.mac[2],
                    val.mac[3], val.mac[4], val.mac[5]);
            m["mac"]=macStr;

            // Tempo desde último heartbeat
            m["last_seen_ms"] = millis() - val.lastSeen;

            // Firmware do módulo (se reportado)
            if (val.firmware.length() > 0) {
                m["firmware"] = val.firmware;
            }
        }

        String s; serializeJson(doc, s);
        Serial.printf("[API] /modules -> %d módulos\n", knownModules.size());
        r->send(200, "application/json", s);
    });

    server.on("/bridge", HTTP_POST, [](AsyncWebServerRequest *r){}, NULL, [](AsyncWebServerRequest *r, uint8_t *data, size_t len, size_t idx, size_t total){
        String msg=""; for(size_t i=0; i<len; i++) msg+=(char)data[i];
        StaticJsonDocument<512> d; deserializeJson(d, msg);

        // Detecta se é comando Vision (set_raw_power) para otimizar
        bool isVisionCommand = false;
        if (d.containsKey("payload")) {
          JsonObject payload = d["payload"];
          if (payload.containsKey("action") &&
              payload["action"].as<String>() == "set_raw_power") {
            isVisionCommand = true;
          }
        }

        // Comandos Vision não vibram (anti-spam já implementado)
        routeMessage(d["target"].as<String>(), msg, isVisionCommand);

        // Resposta rápida (não espera ESP-NOW)
        r->send(200,"application/json","{\"status\":\"ok\"}");
    });

    server.on("/configure-button", HTTP_POST, [](AsyncWebServerRequest *r){}, NULL, [](AsyncWebServerRequest *r, uint8_t *data, size_t len, size_t idx, size_t total){
        DynamicJsonDocument d(1024); deserializeJson(d, data, len);
        int index = d["index"];
        if(index < 0 || index > 3) { r->send(400, "application/json", "{\"status\":\"error_index\"}"); return; }
        String type = d["type"];
        preferences.begin("maestro_cfg", false);
        String pfx = "b" + String(index) + "_";
        if (type == "") {
            buttons[index].active = false; preferences.putBool((pfx + "act").c_str(), false);
            Serial.printf("Botao %d limpo\n", index);
        } else {
            String target = d["target_ip"]; String payload = d["payload"]; int delayMs = d["delay_ms"];
            buttons[index].active = true; buttons[index].targetName = target; buttons[index].payload = payload; buttons[index].delayMs = delayMs;
            preferences.putBool((pfx + "act").c_str(), true); preferences.putString((pfx + "tgt").c_str(), target);
            preferences.putString((pfx + "pay").c_str(), payload); preferences.putInt((pfx + "del").c_str(), delayMs);
            Serial.printf("Botao %d salvo\n", index);
        }
        preferences.end();
        piscarSucesso(); r->send(200,"application/json","{\"status\":\"saved\"}");
    });

    server.on("/configure-hotpotato", HTTP_POST, [](AsyncWebServerRequest *r){}, NULL, [](AsyncWebServerRequest *r, uint8_t *data, size_t len, size_t idx, size_t total){
        DynamicJsonDocument d(512); deserializeJson(d, data, len);
        if(d.containsKey("active")) cfgHotPotatoActive = d["active"];
        if(d.containsKey("sensitivity")) cfgHotPotatoSens = d["sensitivity"];
        if(d.containsKey("max_vib")) cfgHotPotatoMaxVib = d["max_vib"];
        if(d.containsKey("pulse_freq")) cfgHotPotatoPulseFreq = d["pulse_freq"];
        preferences.begin("maestro_cfg", false);
        preferences.putBool("hp_act", cfgHotPotatoActive); preferences.putInt("hp_sens", cfgHotPotatoSens);
        preferences.putInt("hp_vib", cfgHotPotatoMaxVib); preferences.putInt("hp_freq", cfgHotPotatoPulseFreq);
        preferences.end();
        piscarSucesso(); r->send(200,"application/json","{\"status\":\"saved\"}");
    });

    server.on("/configure-vibration", HTTP_POST, [](AsyncWebServerRequest *r){}, NULL, [](AsyncWebServerRequest *r, uint8_t *data, size_t len, size_t idx, size_t total){
        DynamicJsonDocument d(512); deserializeJson(d, data, len);
        if(d.containsKey("v_btn")) cfgVibBtn = d["v_btn"]; if(d.containsKey("v_go")) cfgVibGo = d["v_go"];
        if(d.containsKey("v_ack")) cfgVibAck = d["v_ack"]; if(d.containsKey("v_del")) cfgVibDelay = d["v_del"];
        preferences.begin("maestro_cfg", false);
        preferences.putBool("v_btn", cfgVibBtn); preferences.putBool("v_go", cfgVibGo);
        preferences.putBool("v_ack", cfgVibAck); preferences.putBool("v_del", cfgVibDelay);
        preferences.end();
        piscarSucesso(); r->send(200,"application/json","{\"status\":\"saved\"}");
    });

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);
    server.begin();

    // 6. FINALIZAÇÃO: Liga LED e Motor (Só agora)
    digitalWrite(LED_STATUS, HIGH);
    vibrarMotor(150, 300); // Feedback tátil de "Pronto"

    Serial.println("MAESTRO PRONTO");
}

void loop() {
    // PROCESSA O DNS (IMPEDE WINDOWS DE DESCONECTAR)
    dnsServer.processNextRequest();

    ws.cleanupClients();

    // === MODO OTA: Loop mínimo durante atualização ===
    if (otaInProgress) {
        // Piscar LED rápido (150ms) para indicar OTA em progresso
        if (millis() - lastOtaLedToggle > 150) {
            lastOtaLedToggle = millis();
            otaLedState = !otaLedState;
            digitalWrite(LED_STATUS, otaLedState ? LOW : HIGH);
        }
        delay(5);
        return; // Não processa botões, vibração, bateria, etc.
    }

    checkConnections();
    checkMotor();
    lerBateria();
    cleanupDeadModules();

    // === TIMEOUT DE COMANDOS CONTÍNUOS ===
    // Se passou 300ms sem novo comando, considera que parou
    if (isContinuousMode && (millis() - lastContinuousCommandTime > CONTINUOUS_TIMEOUT)) {
        Serial.println("[VIB] Timeout - Fim controle contínuo");
        isContinuousMode = false;
        lastContinuousTarget = "";
        // Vibração de "parada" (feedback tátil de fim de controle)
        if (cfgVibGo) {
            vibrarMotor(150, 100); // Vibração curta e suave
        }
    }

    if (millis() - lastHpPacketTime > 2000) {
        if (smoothedRssi > -100) { smoothedRssi = -100; ws.textAll("{\"event\":\"hp_update\",\"rssi\":-100}"); }
    }

    checkButton(PIN_GO, 0); checkButton(PIN_1, 1); checkButton(PIN_2, 2); checkButton(PIN_3, 3);
    delay(5);
}