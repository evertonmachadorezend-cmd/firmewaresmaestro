// ════════════════════════════════════════════════════════════════════════════
// MAESTRO CONTROLADOR - V29.0 (SISTEMA REESTRUTURADO)
// ════════════════════════════════════════════════════════════════════════════
//
// 🎮 MODO AÇÃO (Padrão ao ligar):
//    - Botão CENTER = GO (envia comando GO para o app Maestro)
//    - Botões direcionais = Executam atalhos configurados (ESP-NOW direto)
//    - Segurar CENTER por 3s = Entra no modo configuração
//
// ⚙️ MODO CONFIGURAÇÃO:
//    - D-Pad navega nos menus
//    - Primeira opção = "VOLTAR" para modo ação
//    - Configurar atalhos direcionais
//    - Configurar "Modo Takeover" (direcional toma o GO)
//
// 🔄 MODO TAKEOVER:
//    - Um botão direcional pode "tomar" a função do GO
//    - Ex: Pressionar LEFT -> GO dispara o SINO
//    - Pressionar LEFT novamente -> GO volta ao normal
//
// HARDWARE:
//   - 5 Botões: UP(32), DOWN(33), LEFT(25), RIGHT(26), CENTER(27)
//   - Display OLED SSD1306: I2C (SDA=21, SCL=22)
//   - Motor Vibração: GPIO 4
//   - INA219 Bateria: I2C
// ════════════════════════════════════════════════════════════════════════════

#define FIRMWARE_VERSION "29.0"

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
#include <DNSServer.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Update.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ═══════════════════════════════════════════════════════════════════════════
// CONFIGURAÇÕES DE HARDWARE
// ═══════════════════════════════════════════════════════════════════════════

// Display OLED
#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
#define SCREEN_ADDRESS 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// Layout do Display - OTIMIZADO (sem overflow)
#define STATUS_BAR_H   10
#define CONTENT_Y      12
#define LINE_H         11
#define MAX_CHARS      21

// Botões (5 direcionais)
#define BTN_UP     32
#define BTN_DOWN   33
#define BTN_LEFT   25
#define BTN_RIGHT  26
#define BTN_CENTER 27

// Outros pinos
#define LED_STATUS 2
#define PIN_MOTOR  4
#define PWM_FREQ   5000
#define PWM_RES    8

// ═══════════════════════════════════════════════════════════════════════════
// ENUMS E ESTRUTURAS
// ═══════════════════════════════════════════════════════════════════════════

enum ControllerMode { MODE_ACTION = 0, MODE_CONFIG = 1 };
enum MenuScreen {
    MENU_MAIN = 0,
    MENU_CONFIG_DIR,
    MENU_SELECT_MODULE,
    MENU_SYSTEM,
    MENU_INFO
};

struct DirectionalShortcut {
    bool active;
    bool isTakeover;      // Se true, toma o GO quando pressionado
    String moduleName;
    String payload;
    String label;
};

struct ModuleInfo {
    String type;
    String uniqueName;
    uint8_t mac[6];
    unsigned long lastSeen;
    int battery;
    String firmware;
};

struct ButtonConfig {
    bool active;
    String targetName;
    String payload;
    int delayMs;
    bool isMomentary;
    bool isPressed;
};

// ═══════════════════════════════════════════════════════════════════════════
// VARIÁVEIS GLOBAIS
// ═══════════════════════════════════════════════════════════════════════════

// Estado do controlador
ControllerMode currentMode = MODE_ACTION;
MenuScreen currentMenuScreen = MENU_MAIN;
int menuSelection = 0;
int menuScroll = 0;
int configDirection = -1;
bool displayInitialized = false;

// Takeover
bool takeoverActive = false;
int takeoverDirection = -1;
String takeoverModuleName = "";
String takeoverPayload = "";

// Atalhos direcionais
DirectionalShortcut shortcuts[4];
const char* dirNames[4] = {"CIMA", "BAIXO", "ESQ", "DIR"};

// Long-press para config
const unsigned long HOLD_TIME = 3000;
unsigned long centerPressStart = 0;
bool centerHeldForSwitch = false;
bool showingFeedback = false;
unsigned long feedbackTime = 0;

// Botões
int lastBtnState[5] = {HIGH, HIGH, HIGH, HIGH, HIGH};
unsigned long lastBtnPress[5] = {0, 0, 0, 0, 0};
const unsigned long DEBOUNCE = 180;

// Display
unsigned long lastDisplayUpdate = 0;
const unsigned long DISPLAY_INTERVAL = 100;

// Bateria
Adafruit_INA219 ina219;
float currentVoltage = 0.0;
int currentPct = 0;
unsigned long lastBatteryRead = 0;

// Motor
unsigned long motorTurnOffTime = 0;

// Rede
const char* SSID_AP = "Maestro";
const char* PASS_AP = "maestro123";
const int AP_CHANNEL = 6;
IPAddress local_IP(192,168,4,1);
IPAddress gateway(192,168,4,1);
IPAddress subnet(255,255,255,0);

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
DNSServer dnsServer;
Preferences preferences;

std::map<String, ModuleInfo> knownModules;
ButtonConfig buttons[4];
int wsClientCount = 0;
int espNowSendSuccess = 0;
int espNowSendFail = 0;

// Vibração
bool cfgVibBtn = true;
bool cfgVibGo = true;
bool cfgVibAck = true;
bool cfgVibDelay = true;

// Batata Quente
bool cfgHotPotatoActive = false;
int cfgHotPotatoSens = 50;
int cfgHotPotatoMaxVib = 255;
int cfgHotPotatoPulseFreq = 50;
float smoothedRssi = -100.0;
unsigned long lastHpReportTime = 0;
unsigned long lastHpPacketTime = 0;

// Anti-spam
unsigned long lastContinuousCommandTime = 0;
String lastContinuousTarget = "";
bool isContinuousMode = false;
const unsigned long CONTINUOUS_TIMEOUT = 300;

// Blink
unsigned long lastBlinkTime = 0;
bool ledState = LOW;

// OTA
bool otaInProgress = false;
size_t otaTotalSize = 0;
size_t otaReceivedSize = 0;
unsigned long lastOtaLedToggle = 0;
bool otaLedState = false;
size_t otaContentLength = 0;

// ═══════════════════════════════════════════════════════════════════════════
// ÍCONES (BITMAPS 8x8)
// ═══════════════════════════════════════════════════════════════════════════

const unsigned char PROGMEM iconBattery[] = {
    0b01111110, 0b11111111, 0b10000001, 0b10000001,
    0b10000001, 0b10000001, 0b11111111, 0b01111110
};

const unsigned char PROGMEM iconBatteryLow[] = {
    0b01111110, 0b11111111, 0b10000001, 0b10000001,
    0b10011001, 0b10011001, 0b11111111, 0b01111110
};

const unsigned char PROGMEM iconWifi[] = {
    0b00000000, 0b00111100, 0b01000010, 0b00011000,
    0b00100100, 0b00000000, 0b00011000, 0b00011000
};

const unsigned char PROGMEM iconModule[] = {
    0b00111100, 0b01000010, 0b10011001, 0b10100101,
    0b10100101, 0b10011001, 0b01000010, 0b00111100
};

const unsigned char PROGMEM iconApp[] = {
    0b01111110, 0b10000001, 0b10111101, 0b10100101,
    0b10100101, 0b10111101, 0b10000001, 0b01111110
};

// ═══════════════════════════════════════════════════════════════════════════
// PROTÓTIPOS
// ═══════════════════════════════════════════════════════════════════════════

void initDisplay();
void updateDisplay();
void drawStatusBar();
void drawActionScreen();
void drawMenuScreen();
void drawInfoScreen(const char* title, const char* lines[], int count);
void checkModeSwitch();
void switchToAction();
void switchToConfig();
void handleButtonPress(int btn);
void executeShortcut(int dir);
void toggleTakeover(int dir);
void sendGoCommand();
void vibrarMotor(int intensidade, int duracaoMs);
void checkMotor();
void saveShortcuts();
void loadShortcuts();
void savePreferences();
void routeMessage(String target, String fullJson, bool suppressVibration);
void sendToMac(const uint8_t* targetMac, String jsonString);
void addPeerIfNeeded(const uint8_t* mac);
bool peerExists(const uint8_t* mac);
void notifyAppButtonPress(int index);
void notifyAppModuleUpdate();
void forwardModuleEventToApp(String moduleName, JsonObject payload);
void lerBateria();
void checkConnections();
void cleanupDeadModules();
String getUniqueSuffix(const uint8_t* mac);
void scanI2CDevices();

// ═══════════════════════════════════════════════════════════════════════════
// DISPLAY - INICIALIZAÇÃO
// ═══════════════════════════════════════════════════════════════════════════

void initDisplay() {
    Serial.println("[OLED] Iniciando...");

    if (display.begin(SSD1306_SWITCHCAPVCC, SCREEN_ADDRESS)) {
        displayInitialized = true;
        Serial.println("[OLED] OK!");
    } else {
        Serial.println("[OLED] ERRO!");
        return;
    }

    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(25, 25);
    display.println("MAESTRO v29");
    display.setCursor(30, 40);
    display.println("Iniciando...");
    display.display();
    delay(1500);
}

// ═══════════════════════════════════════════════════════════════════════════
// DISPLAY - BARRA DE STATUS
// ═══════════════════════════════════════════════════════════════════════════

void drawStatusBar() {
    display.fillRect(0, 0, SCREEN_WIDTH, STATUS_BAR_H, SSD1306_BLACK);
    display.drawLine(0, STATUS_BAR_H, SCREEN_WIDTH, STATUS_BAR_H, SSD1306_WHITE);

    int x = 2;

    // Bateria
    display.drawBitmap(x, 1, currentPct <= 20 ? iconBatteryLow : iconBattery, 8, 8, SSD1306_WHITE);
    x += 10;
    display.setCursor(x, 1);
    display.printf("%d%%", currentPct);
    x += 22;

    // Wi-Fi/App
    display.drawBitmap(x, 1, wsClientCount > 0 ? iconApp : iconWifi, 8, 8, SSD1306_WHITE);
    x += 12;

    // Módulos
    int modCount = knownModules.size();
    if (modCount > 0) {
        display.drawBitmap(x, 1, iconModule, 8, 8, SSD1306_WHITE);
        x += 10;
        display.setCursor(x, 1);
        display.printf("%d", modCount);
    }

    // Modo (canto direito)
    display.setCursor(SCREEN_WIDTH - 22, 1);
    display.print(currentMode == MODE_ACTION ? "ACT" : "CFG");

    // Takeover indicator
    if (takeoverActive) {
        display.setCursor(SCREEN_WIDTH - 42, 1);
        display.print("TK");
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// DISPLAY - TELA MODO AÇÃO (Responsiva, sem overflow)
// ═══════════════════════════════════════════════════════════════════════════

void drawActionScreen() {
    display.fillRect(0, CONTENT_Y, SCREEN_WIDTH, SCREEN_HEIGHT - CONTENT_Y, SSD1306_BLACK);

    int cx = SCREEN_WIDTH / 2;
    int cy = 38;

    // Título
    if (takeoverActive) {
        display.setCursor(20, CONTENT_Y);
        display.print("TAKEOVER:");
        display.setCursor(70, CONTENT_Y);
        display.print(takeoverModuleName.substring(0, 8));
    } else {
        display.setCursor(35, CONTENT_Y);
        display.print("MODO ACAO");
    }

    // D-Pad visual compacto
    // CIMA
    display.setCursor(cx - 2, cy - 14);
    display.print("^");
    if (shortcuts[0].active) {
        String lbl = shortcuts[0].label.substring(0, 5);
        display.setCursor(cx - (lbl.length() * 3), cy - 6);
        display.print(lbl);
    }

    // BAIXO
    display.setCursor(cx - 2, cy + 8);
    display.print("v");
    if (shortcuts[1].active) {
        String lbl = shortcuts[1].label.substring(0, 5);
        display.setCursor(cx - (lbl.length() * 3), cy + 16);
        display.print(lbl);
    }

    // ESQUERDA
    display.setCursor(cx - 20, cy);
    display.print("<");
    if (shortcuts[2].active) {
        display.setCursor(2, cy);
        display.print(shortcuts[2].label.substring(0, 4));
    }

    // DIREITA
    display.setCursor(cx + 16, cy);
    display.print(">");
    if (shortcuts[3].active) {
        display.setCursor(SCREEN_WIDTH - 28, cy);
        display.print(shortcuts[3].label.substring(0, 4));
    }

    // Centro (GO)
    display.drawCircle(cx, cy, 5, SSD1306_WHITE);
    display.setCursor(cx - 4, cy - 3);
    display.print("GO");

    // Instrução inferior
    display.setCursor(4, SCREEN_HEIGHT - 8);
    display.print("3s CENTER = Config");
}

// ═══════════════════════════════════════════════════════════════════════════
// DISPLAY - TELA MENU CONFIGURAÇÃO
// ═══════════════════════════════════════════════════════════════════════════

void drawMenuScreen() {
    display.fillRect(0, CONTENT_Y, SCREEN_WIDTH, SCREEN_HEIGHT - CONTENT_Y, SSD1306_BLACK);

    const char* title = "";
    const char** items = nullptr;
    int itemCount = 0;

    // Define itens baseado no menu atual
    static const char* mainItems[] = {
        ">> VOLTAR <<",
        "Config CIMA",
        "Config BAIXO",
        "Config ESQ",
        "Config DIR",
        "Sistema"
    };
    static const int mainCount = 6;

    static const char* sysItems[] = {
        "<< Voltar",
        "Info Wi-Fi",
        "Info Firmware",
        "Reiniciar",
        "Reset Fabrica"
    };
    static const int sysCount = 5;

    static char dirItems[6][20];
    static const char* dirItemPtrs[6];
    static int dirCount = 0;

    switch (currentMenuScreen) {
        case MENU_MAIN:
            title = "CONFIGURACAO";
            items = mainItems;
            itemCount = mainCount;
            break;

        case MENU_SYSTEM:
            title = "SISTEMA";
            items = sysItems;
            itemCount = sysCount;
            break;

        case MENU_CONFIG_DIR:
            snprintf(dirItems[0], 20, "<< Voltar");
            snprintf(dirItems[1], 20, "Atalho Direto");
            snprintf(dirItems[2], 20, "Takeover GO");
            snprintf(dirItems[3], 20, "Limpar");
            dirCount = 4;
            for (int i = 0; i < dirCount; i++) dirItemPtrs[i] = dirItems[i];

            title = dirNames[configDirection];
            items = dirItemPtrs;
            itemCount = dirCount;
            break;

        case MENU_SELECT_MODULE:
            snprintf(dirItems[0], 20, "<< Voltar");
            dirCount = 1;
            for (auto const& [key, val] : knownModules) {
                if (dirCount >= 6) break;
                snprintf(dirItems[dirCount], 20, "%s", val.uniqueName.substring(0, 15).c_str());
                dirCount++;
            }
            for (int i = 0; i < dirCount; i++) dirItemPtrs[i] = dirItems[i];

            title = "MODULOS";
            items = dirItemPtrs;
            itemCount = dirCount;
            break;

        default:
            break;
    }

    // Título
    display.setCursor(2, CONTENT_Y);
    display.print(title);
    display.drawLine(0, CONTENT_Y + 9, SCREEN_WIDTH, CONTENT_Y + 9, SSD1306_WHITE);

    // Itens do menu (máximo 4 visíveis)
    int startY = CONTENT_Y + 12;
    int visible = 4;

    if (menuSelection < menuScroll) menuScroll = menuSelection;
    if (menuSelection >= menuScroll + visible) menuScroll = menuSelection - visible + 1;

    for (int i = 0; i < visible && (i + menuScroll) < itemCount; i++) {
        int idx = i + menuScroll;
        int y = startY + (i * LINE_H);

        if (idx == menuSelection) {
            display.fillRect(0, y - 1, SCREEN_WIDTH, LINE_H, SSD1306_WHITE);
            display.setTextColor(SSD1306_BLACK);
        } else {
            display.setTextColor(SSD1306_WHITE);
        }

        display.setCursor(4, y);
        display.print(items[idx]);
        display.setTextColor(SSD1306_WHITE);
    }

    // Indicadores de scroll
    if (menuScroll > 0) {
        display.setCursor(SCREEN_WIDTH - 6, startY);
        display.print("^");
    }
    if (menuScroll + visible < itemCount) {
        display.setCursor(SCREEN_WIDTH - 6, SCREEN_HEIGHT - 10);
        display.print("v");
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// DISPLAY - ATUALIZAÇÃO
// ═══════════════════════════════════════════════════════════════════════════

void updateDisplay() {
    if (!displayInitialized) return;

    if (showingFeedback) {
        if (millis() - feedbackTime < 1000) return;
        showingFeedback = false;
    }

    if (millis() - lastDisplayUpdate < DISPLAY_INTERVAL) return;
    lastDisplayUpdate = millis();

    display.clearDisplay();
    drawStatusBar();

    if (currentMode == MODE_ACTION) {
        drawActionScreen();
    } else {
        drawMenuScreen();
    }

    display.display();
}

void showFeedback(const char* line1, const char* line2) {
    display.clearDisplay();
    display.setTextSize(2);
    display.setCursor(10, 20);
    display.print(line1);
    display.setCursor(10, 40);
    display.print(line2);
    display.display();
    display.setTextSize(1);
    showingFeedback = true;
    feedbackTime = millis();
}

// ═══════════════════════════════════════════════════════════════════════════
// SISTEMA DE MODOS
// ═══════════════════════════════════════════════════════════════════════════

void checkModeSwitch() {
    int state = digitalRead(BTN_CENTER);

    if (state == LOW) {
        if (centerPressStart == 0) {
            centerPressStart = millis();
            centerHeldForSwitch = false;
        } else if (!centerHeldForSwitch && (millis() - centerPressStart >= HOLD_TIME)) {
            centerHeldForSwitch = true;
            if (currentMode == MODE_ACTION) {
                switchToConfig();
            } else {
                switchToAction();
            }
        }
    } else {
        centerPressStart = 0;
        centerHeldForSwitch = false;
    }
}

void switchToAction() {
    currentMode = MODE_ACTION;
    takeoverActive = false;
    takeoverDirection = -1;

    vibrarMotor(255, 100);
    delay(80);
    vibrarMotor(255, 100);

    showFeedback("MODO", "ACAO");

    Serial.println("[MODE] -> ACAO");
    ws.textAll("{\"event\":\"mode_change\",\"mode\":\"action\"}");
}

void switchToConfig() {
    currentMode = MODE_CONFIG;
    currentMenuScreen = MENU_MAIN;
    menuSelection = 0;
    menuScroll = 0;

    vibrarMotor(255, 100);
    delay(80);
    vibrarMotor(255, 100);
    delay(80);
    vibrarMotor(255, 100);

    showFeedback("MODO", "CONFIG");

    Serial.println("[MODE] -> CONFIG");
    ws.textAll("{\"event\":\"mode_change\",\"mode\":\"config\"}");
}

// ═══════════════════════════════════════════════════════════════════════════
// TRATAMENTO DE BOTÕES
// ═══════════════════════════════════════════════════════════════════════════

void handleButtonPress(int btn) {
    Serial.printf("[BTN] %d pressed, mode=%s\n", btn, currentMode == MODE_ACTION ? "ACT" : "CFG");

    if (currentMode == MODE_ACTION) {
        // MODO AÇÃO
        if (btn == 4) { // CENTER
            if (!centerHeldForSwitch) {
                // 🔧 FIX: SEMPRE notifica o app quando CENTER é pressionado
                notifyAppButtonPress(4);
                
                if (takeoverActive) {
                    // GO envia para o módulo takeover
                    executeShortcut(takeoverDirection);
                } else {
                    // GO normal → envia comando GO via WebSocket
                    sendGoCommand();
                }
            }
        } else if (btn >= 0 && btn < 4) {
            // 🔧 FIX: SEMPRE notifica o app quando botão direcional é pressionado
            // Isso permite que o aplicativo detecte e configure os botões
            notifyAppButtonPress(btn);
            
            // Direcional - executa shortcut se configurado
            if (shortcuts[btn].active) {
                if (shortcuts[btn].isTakeover) {
                    toggleTakeover(btn);
                } else {
                    executeShortcut(btn);
                }
            } else {
                // Botão sem shortcut - apenas feedback tátil
                vibrarMotor(50, 30);
            }
        }
    } else {
        // MODO CONFIG - Navegação
        vibrarMotor(80, 30);

        switch (btn) {
            case 0: // UP
                menuSelection--;
                if (menuSelection < 0) {
                    int count = getMenuItemCount();
                    menuSelection = count - 1;
                }
                break;

            case 1: // DOWN
                menuSelection++;
                if (menuSelection >= getMenuItemCount()) {
                    menuSelection = 0;
                }
                break;

            case 2: // LEFT - Voltar
                handleMenuBack();
                break;

            case 3: // RIGHT - Entrar
            case 4: // CENTER - Selecionar
                handleMenuSelect();
                break;
        }
    }
}

int getMenuItemCount() {
    switch (currentMenuScreen) {
        case MENU_MAIN: return 6;
        case MENU_SYSTEM: return 5;
        case MENU_CONFIG_DIR: return 4;
        case MENU_SELECT_MODULE: return 1 + knownModules.size();
        default: return 1;
    }
}

void handleMenuBack() {
    switch (currentMenuScreen) {
        case MENU_MAIN:
            switchToAction();
            break;
        case MENU_SYSTEM:
        case MENU_CONFIG_DIR:
            currentMenuScreen = MENU_MAIN;
            menuSelection = 0;
            menuScroll = 0;
            break;
        case MENU_SELECT_MODULE:
            currentMenuScreen = MENU_CONFIG_DIR;
            menuSelection = 0;
            menuScroll = 0;
            break;
        default:
            currentMenuScreen = MENU_MAIN;
            menuSelection = 0;
            break;
    }
}

void handleMenuSelect() {
    switch (currentMenuScreen) {
        case MENU_MAIN:
            switch (menuSelection) {
                case 0: switchToAction(); break;
                case 1: configDirection = 0; currentMenuScreen = MENU_CONFIG_DIR; menuSelection = 0; break;
                case 2: configDirection = 1; currentMenuScreen = MENU_CONFIG_DIR; menuSelection = 0; break;
                case 3: configDirection = 2; currentMenuScreen = MENU_CONFIG_DIR; menuSelection = 0; break;
                case 4: configDirection = 3; currentMenuScreen = MENU_CONFIG_DIR; menuSelection = 0; break;
                case 5: currentMenuScreen = MENU_SYSTEM; menuSelection = 0; break;
            }
            break;

        case MENU_SYSTEM:
            switch (menuSelection) {
                case 0: handleMenuBack(); break;
                case 1: showWifiInfo(); break;
                case 2: showFirmwareInfo(); break;
                case 3: ESP.restart(); break;
                case 4: factoryReset(); break;
            }
            break;

        case MENU_CONFIG_DIR:
            switch (menuSelection) {
                case 0: handleMenuBack(); break;
                case 1: currentMenuScreen = MENU_SELECT_MODULE; menuSelection = 0; break;
                case 2:
                    // Takeover
                    currentMenuScreen = MENU_SELECT_MODULE;
                    menuSelection = 0;
                    break;
                case 3:
                    // Limpar
                    shortcuts[configDirection].active = false;
                    shortcuts[configDirection].moduleName = "";
                    shortcuts[configDirection].label = "";
                    shortcuts[configDirection].isTakeover = false;
                    saveShortcuts();
                    vibrarMotor(150, 100);
                    handleMenuBack();
                    break;
            }
            break;

        case MENU_SELECT_MODULE:
            if (menuSelection == 0) {
                handleMenuBack();
            } else {
                // Seleciona módulo
                int idx = 0;
                for (auto const& [key, val] : knownModules) {
                    if (idx == menuSelection - 1) {
                        shortcuts[configDirection].active = true;
                        shortcuts[configDirection].moduleName = val.uniqueName;
                        shortcuts[configDirection].payload = "{\"action\":\"go\"}";
                        shortcuts[configDirection].label = val.uniqueName.substring(0, 6);
                        // Verifica se é takeover (baseado na seleção anterior)
                        // (simplificado para atalho direto por padrão)
                        shortcuts[configDirection].isTakeover = false;
                        saveShortcuts();
                        vibrarMotor(200, 150);

                        currentMenuScreen = MENU_MAIN;
                        menuSelection = 0;
                        break;
                    }
                    idx++;
                }
            }
            break;
    }
}

void showWifiInfo() {
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("=== Wi-Fi ===");
    display.println();
    display.print("SSID: ");
    display.println(SSID_AP);
    display.print("IP: ");
    display.println(WiFi.softAPIP());
    display.print("Canal: ");
    display.println(AP_CHANNEL);
    display.print("Clientes: ");
    display.println(WiFi.softAPgetStationNum());
    display.display();
    delay(3000);
}

void showFirmwareInfo() {
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("=== Firmware ===");
    display.println();
    display.print("Versao: ");
    display.println(FIRMWARE_VERSION);
    display.println("Build: Reestruturado");
    display.println("OTA: Ativo");
    display.println();
    display.print("ESP-NOW OK: ");
    display.println(espNowSendSuccess);
    display.print("ESP-NOW FAIL: ");
    display.println(espNowSendFail);
    display.display();
    delay(3000);
}

void factoryReset() {
    preferences.begin("maestro_cfg", false);
    preferences.clear();
    preferences.end();
    display.clearDisplay();
    display.setCursor(20, 28);
    display.print("Reset OK!");
    display.display();
    vibrarMotor(255, 500);
    delay(1500);
    ESP.restart();
}

// ═══════════════════════════════════════════════════════════════════════════
// EXECUÇÃO DE COMANDOS
// ═══════════════════════════════════════════════════════════════════════════

void sendGoCommand() {
    Serial.println("[GO] Enviando comando GO");
    // Envia evento GO via WebSocket para o app
    ws.textAll("{\"event\":\"go_pressed\",\"button\":\"center\"}");
    // Vibração de feedback
    if (cfgVibGo) vibrarMotor(200, 120);
}

void executeShortcut(int dir) {
    if (dir < 0 || dir > 3) return;
    DirectionalShortcut& s = shortcuts[dir];

    if (!s.active || s.moduleName.length() == 0) {
        vibrarMotor(50, 30);
        Serial.printf("[SHORTCUT] %d nao configurado\n", dir);
        return;
    }

    StaticJsonDocument<512> doc;
    doc["target"] = s.moduleName;

    StaticJsonDocument<256> payloadDoc;
    if (deserializeJson(payloadDoc, s.payload) == DeserializationError::Ok) {
        doc["payload"] = payloadDoc.as<JsonObject>();
    } else {
        doc.createNestedObject("payload")["action"] = "go";
    }

    String json;
    serializeJson(doc, json);
    routeMessage(s.moduleName, json, false);

    Serial.printf("[SHORTCUT] %d -> %s\n", dir, s.moduleName.c_str());
    if (cfgVibBtn) vibrarMotor(150, 80);
}

void toggleTakeover(int dir) {
    if (takeoverActive && takeoverDirection == dir) {
        // Desativa takeover
        takeoverActive = false;
        takeoverDirection = -1;
        takeoverModuleName = "";
        vibrarMotor(150, 50);
        delay(50);
        vibrarMotor(150, 50);
        Serial.println("[TAKEOVER] Desativado");
    } else {
        // Ativa takeover
        takeoverActive = true;
        takeoverDirection = dir;
        takeoverModuleName = shortcuts[dir].moduleName;
        takeoverPayload = shortcuts[dir].payload;
        vibrarMotor(200, 100);
        Serial.printf("[TAKEOVER] Ativado: %s\n", takeoverModuleName.c_str());
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// PERSISTÊNCIA
// ═══════════════════════════════════════════════════════════════════════════

void saveShortcuts() {
    preferences.begin("maestro_cfg", false);
    for (int i = 0; i < 4; i++) {
        String pfx = "sc" + String(i) + "_";
        preferences.putBool((pfx + "act").c_str(), shortcuts[i].active);
        preferences.putBool((pfx + "tak").c_str(), shortcuts[i].isTakeover);
        preferences.putString((pfx + "mod").c_str(), shortcuts[i].moduleName);
        preferences.putString((pfx + "pay").c_str(), shortcuts[i].payload);
        preferences.putString((pfx + "lbl").c_str(), shortcuts[i].label);
    }
    preferences.end();
    Serial.println("[SAVE] Shortcuts salvos");
}

void loadShortcuts() {
    preferences.begin("maestro_cfg", true);
    for (int i = 0; i < 4; i++) {
        String pfx = "sc" + String(i) + "_";
        shortcuts[i].active = preferences.getBool((pfx + "act").c_str(), false);
        shortcuts[i].isTakeover = preferences.getBool((pfx + "tak").c_str(), false);
        shortcuts[i].moduleName = preferences.getString((pfx + "mod").c_str(), "");
        shortcuts[i].payload = preferences.getString((pfx + "pay").c_str(), "{}");
        shortcuts[i].label = preferences.getString((pfx + "lbl").c_str(), "");
    }
    preferences.end();
    Serial.println("[LOAD] Shortcuts carregados");
}

void savePreferences() {
    preferences.begin("maestro_cfg", false);
    preferences.putBool("v_btn", cfgVibBtn);
    preferences.putBool("v_go", cfgVibGo);
    preferences.putBool("v_ack", cfgVibAck);
    preferences.putBool("v_del", cfgVibDelay);
    preferences.putBool("hp_act", cfgHotPotatoActive);
    preferences.putInt("hp_sens", cfgHotPotatoSens);
    preferences.putInt("hp_vib", cfgHotPotatoMaxVib);
    preferences.end();
}

// ═══════════════════════════════════════════════════════════════════════════
// MOTOR E BATERIA
// ═══════════════════════════════════════════════════════════════════════════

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

void lerBateria() {
    if (millis() - lastBatteryRead > 5000) {
        lastBatteryRead = millis();
        float v = ina219.getBusVoltage_V();
        int pct = map((int)(v * 100), 320, 420, 0, 100);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        currentPct = pct;
        currentVoltage = v;
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// REDE E ESP-NOW
// ═══════════════════════════════════════════════════════════════════════════

void routeMessage(String target, String fullJson, bool suppressVibration) {
    target.toLowerCase();
    Serial.println("[ROUTE] " + target);

    bool sent = false;

    if (target == "all") {
        uint8_t br[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        sendToMac(br, fullJson);
        sent = true;
    } else if (knownModules.count(target)) {
        sendToMac(knownModules[target].mac, fullJson);
        sent = true;
    } else {
        uint8_t br[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        sendToMac(br, fullJson);
        sent = true;
    }

    if (sent && !suppressVibration && cfgVibGo) {
        vibrarMotor(255, 100);
    }
}

void sendToMac(const uint8_t* targetMac, String jsonString) {
    addPeerIfNeeded(targetMac);
    esp_now_send(targetMac, (uint8_t*)jsonString.c_str(), jsonString.length());
}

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

void OnDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) espNowSendSuccess++;
    else espNowSendFail++;
}

void OnDataRecv(const esp_now_recv_info_t * info, const uint8_t *data, int len) {
    String msg = "";
    for (int i = 0; i < len; i++) msg += (char)data[i];

    addPeerIfNeeded(info->src_addr);

    StaticJsonDocument<512> doc;
    if (deserializeJson(doc, msg)) return;

    String typeRaw = doc["name"].as<String>();
    String msgType = doc["type"];

    // 🔧 FIX: Usa ID moderno (campo "id") se disponível, senão fallback legado
    // Consistente com maestro_controle.ino V27.17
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

    if (msgType == "hb") {
        bool isNew = (knownModules.find(uniqueID) == knownModules.end());

        ModuleInfo mi;
        mi.type = typeRaw;
        mi.uniqueName = uniqueID;
        memcpy(mi.mac, info->src_addr, 6);
        mi.lastSeen = millis();
        mi.battery = doc["battery_pct"] | 0;
        mi.firmware = doc["firmware"] | "";
        knownModules[uniqueID] = mi;

        String pong = "{\"target\":\"" + uniqueID + "\",\"payload\":{\"action\":\"pong\"}}";
        sendToMac(info->src_addr, pong);

        if (isNew) {
            Serial.printf("[NOVO] %s | MAC: %s\n", uniqueID.c_str(), macStr);
            notifyAppModuleUpdate();
            vibrarMotor(255, 400);
        }
    } else if (msgType == "evt") {
        if (knownModules.count(uniqueID)) knownModules[uniqueID].lastSeen = millis();
        forwardModuleEventToApp(uniqueID, doc["payload"]);
        if (cfgVibAck) vibrarMotor(200, 150);
    }
}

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
    String json;
    serializeJson(doc, json);
    ws.textAll(json);
}

void checkConnections() {
    if (millis() - lastBlinkTime > 1000) {
        lastBlinkTime = millis();
        ledState = !ledState;
        digitalWrite(LED_STATUS, ledState);
    }
}

void cleanupDeadModules() {
    unsigned long now = millis();
    bool changed = false;
    for (auto it = knownModules.begin(); it != knownModules.end(); ) {
        if (now - it->second.lastSeen > 15000) {
            it = knownModules.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) notifyAppModuleUpdate();
}

String getUniqueSuffix(const uint8_t* mac) {
    char buf[3];
    snprintf(buf, sizeof(buf), "%02X", mac[5]);
    return String(buf);
}

void scanI2CDevices() {
    Serial.println("[I2C] Escaneando...");
    int count = 0;
    for (byte addr = 1; addr < 127; addr++) {
        Wire.beginTransmission(addr);
        if (Wire.endTransmission() == 0) {
            Serial.printf("[I2C] 0x%02X\n", addr);
            count++;
        }
    }
    Serial.printf("[I2C] %d dispositivo(s)\n", count);
}

// ═══════════════════════════════════════════════════════════════════════════
// WEBSOCKET
// ═══════════════════════════════════════════════════════════════════════════

void handleWebSocketMessage(void *arg, uint8_t *data, size_t len) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
        data[len] = 0;

        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, data, len)) return;

        if (doc.containsKey("cmd")) {
            String cmd = doc["cmd"].as<String>();
            if (cmd == "switch_mode") {
                if (currentMode == MODE_ACTION) switchToConfig();
                else switchToAction();
            } else if (cmd == "go") {
                if (currentMode == MODE_ACTION) sendGoCommand();
            }
        }
    }
}

void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
    switch (type) {
        case WS_EVT_CONNECT:
            wsClientCount++;
            {
                String connMsg = "{\"event\":\"connected\",\"version\":\"";
                connMsg += FIRMWARE_VERSION;
                connMsg += "\",\"type\":\"controlador\"}";
                client->text(connMsg);
            }
            break;
        case WS_EVT_DISCONNECT:
            wsClientCount--;
            if (wsClientCount < 0) wsClientCount = 0;
            break;
        case WS_EVT_DATA:
            handleWebSocketMessage(arg, data, len);
            break;
        default:
            break;
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// SETUP
// ═══════════════════════════════════════════════════════════════════════════

void setup() {
    WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
    Serial.begin(115200);
    delay(500);
    Serial.println("\n=== MAESTRO v29.0 ===");

    // I2C
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    scanI2CDevices();

    // Display
    initDisplay();

    // Motor
    pinMode(PIN_MOTOR, OUTPUT);
    ledcAttach(PIN_MOTOR, PWM_FREQ, PWM_RES);
    ledcWrite(PIN_MOTOR, 0);

    // Bateria
    if (!ina219.begin()) Serial.println("[INA219] ERRO");

    // LED
    pinMode(LED_STATUS, OUTPUT);
    digitalWrite(LED_STATUS, LOW);

    // Botões
    pinMode(BTN_UP, INPUT_PULLUP);
    pinMode(BTN_DOWN, INPUT_PULLUP);
    pinMode(BTN_LEFT, INPUT_PULLUP);
    pinMode(BTN_RIGHT, INPUT_PULLUP);
    pinMode(BTN_CENTER, INPUT_PULLUP);

    // Wi-Fi
    WiFi.mode(WIFI_AP_STA);
    esp_wifi_set_ps(WIFI_PS_NONE);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    WiFi.softAPConfig(local_IP, gateway, subnet);
    esp_wifi_set_channel(AP_CHANNEL, WIFI_SECOND_CHAN_NONE);
    WiFi.softAP(SSID_AP, PASS_AP, AP_CHANNEL, 0, 4);
    Serial.print("AP IP: ");
    Serial.println(WiFi.softAPIP());

    // DNS
    dnsServer.start(53, "*", local_IP);

    // ESP-NOW
    if (esp_now_init() != ESP_OK) {
        Serial.println("[ESP-NOW] ERRO");
        ESP.restart();
    }
    esp_now_register_recv_cb(OnDataRecv);
    esp_now_register_send_cb(OnDataSent);

    esp_now_peer_info_t peer = {};
    uint8_t br[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    memcpy(peer.peer_addr, br, 6);
    peer.channel = 0;
    peer.encrypt = false;
    peer.ifidx = WIFI_IF_AP;
    esp_now_add_peer(&peer);

    // Preferências
    preferences.begin("maestro_cfg", false);
    cfgVibBtn = preferences.getBool("v_btn", true);
    cfgVibGo = preferences.getBool("v_go", true);
    cfgVibAck = preferences.getBool("v_ack", true);
    cfgVibDelay = preferences.getBool("v_del", true);

    for (int i = 0; i < 4; i++) {
        String pfx = "b" + String(i) + "_";
        buttons[i].active = preferences.getBool((pfx + "act").c_str(), false);
        buttons[i].targetName = preferences.getString((pfx + "tgt").c_str(), "");
        buttons[i].payload = preferences.getString((pfx + "pay").c_str(), "{}");
        buttons[i].delayMs = preferences.getInt((pfx + "del").c_str(), 0);
    }
    preferences.end();

    loadShortcuts();

    // Rotas HTTP
    server.on("/ping", HTTP_GET, [](AsyncWebServerRequest *r) {
        r->send(200, "text/plain", "pong");
    });

    server.on("/modules", HTTP_GET, [](AsyncWebServerRequest *r) {
        DynamicJsonDocument doc(4096);
        doc["status"] = "ok";
        doc["count"] = knownModules.size();
        doc["mode"] = currentMode == MODE_ACTION ? "action" : "config";
        JsonArray arr = doc.createNestedArray("modules");

        JsonObject self = arr.createNestedObject();
        self["module"] = "maestro";
        self["ip"] = WiFi.softAPIP().toString();
        self["battery_pct"] = currentPct;
        self["version"] = FIRMWARE_VERSION;
        self["type"] = "controlador";
        self["ota_ready"] = !otaInProgress;

        for (auto const& [key, val] : knownModules) {
            JsonObject m = arr.createNestedObject();
            m["module"] = val.uniqueName;
            m["type"] = val.type;
            m["battery_pct"] = val.battery;

            // 🔧 FIX: Inclui MAC Address (consistente com V27.17)
            char macStr[18];
            sprintf(macStr, "%02X:%02X:%02X:%02X:%02X:%02X",
                    val.mac[0], val.mac[1], val.mac[2],
                    val.mac[3], val.mac[4], val.mac[5]);
            m["mac"] = macStr;

            // Tempo desde último heartbeat
            m["last_seen_ms"] = millis() - val.lastSeen;

            // Firmware do módulo (se reportado)
            if (val.firmware.length() > 0) {
                m["firmware"] = val.firmware;
            }
        }

        String s;
        serializeJson(doc, s);
        r->send(200, "application/json", s);
    });

    server.on("/bridge", HTTP_POST, [](AsyncWebServerRequest *r){}, NULL,
    [](AsyncWebServerRequest *r, uint8_t *data, size_t len, size_t idx, size_t total) {
        String msg = "";
        for (size_t i = 0; i < len; i++) msg += (char)data[i];
        StaticJsonDocument<512> d;
        deserializeJson(d, msg);
        routeMessage(d["target"].as<String>(), msg, false);
        r->send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // ======== FIRMWARE VERSION ROUTE ========
    server.on("/firmware-version", HTTP_GET, [](AsyncWebServerRequest *r){
        DynamicJsonDocument doc(256);
        doc["version"] = FIRMWARE_VERSION;
        doc["type"] = "controlador";
        doc["hardware"] = "oled";
        doc["ota_ready"] = !otaInProgress;
        String s; serializeJson(doc, s);
        r->send(200, "application/json", s);
    });

    // ======== OTA UPDATE ROUTE ========
    server.on("/update", HTTP_POST,
        // Callback de finalização
        [](AsyncWebServerRequest *request) {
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
                // Display feedback
                if (displayInitialized) {
                    display.clearDisplay();
                    display.setCursor(10, 20);
                    display.setTextSize(2);
                    display.println("OTA OK!");
                    display.setTextSize(1);
                    display.setCursor(10, 48);
                    display.println("Reiniciando...");
                    display.display();
                }
                delay(1500);
                ESP.restart();
            } else {
                Serial.println("[OTA] ❌ Atualização falhou!");
                ws.textAll("{\"event\":\"ota_fail\"}");
                // Feedback visual: piscar erro
                for (int i = 0; i < 3; i++) {
                    digitalWrite(LED_STATUS, LOW); delay(300);
                    digitalWrite(LED_STATUS, HIGH); delay(300);
                }
                vibrarMotor(100, 200);
                if (displayInitialized) {
                    showFeedback("OTA FALHOU!", "Tente novamente");
                }
            }
        },
        // Callback de upload (recebe chunks do arquivo)
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            if (index == 0) {
                // Início do upload
                otaInProgress = true;
                ledcWrite(PIN_MOTOR, 0); // Desliga motor imediatamente
                motorTurnOffTime = 0;
                Serial.printf("[OTA] Iniciando upload: %s\n", filename.c_str());
                ws.textAll("{\"event\":\"ota_start\"}");

                // Feedback no display
                if (displayInitialized) {
                    display.clearDisplay();
                    display.setCursor(10, 20);
                    display.setTextSize(2);
                    display.println("OTA...");
                    display.setTextSize(1);
                    display.setCursor(10, 48);
                    display.println("Recebendo firmware");
                    display.display();
                }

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
            if (len > 0) {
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

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);
    server.begin();

    // Finalização
    digitalWrite(LED_STATUS, HIGH);
    vibrarMotor(150, 200);

    Serial.printf("MAESTRO v%s PRONTO\n", FIRMWARE_VERSION);
}

// ═══════════════════════════════════════════════════════════════════════════
// LOOP
// ═══════════════════════════════════════════════════════════════════════════

void loop() {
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
        // Display OTA progress
        if (displayInitialized && millis() % 500 < 10) {
            display.fillRect(10, 48, 108, 10, SSD1306_BLACK);
            display.setCursor(10, 48);
            display.print("Recebendo firmware...");
            display.display();
        }
        delay(5);
        return; // Não processa botões, vibração, bateria, etc.
    }

    checkConnections();
    checkMotor();
    lerBateria();
    cleanupDeadModules();

    // Long-press CENTER para trocar modo
    checkModeSwitch();

    // Timeout comandos contínuos
    if (isContinuousMode && (millis() - lastContinuousCommandTime > CONTINUOUS_TIMEOUT)) {
        isContinuousMode = false;
        lastContinuousTarget = "";
    }

    // Verificar botões
    int pins[5] = {BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT, BTN_CENTER};
    for (int i = 0; i < 5; i++) {
        int reading = digitalRead(pins[i]);
        if (reading == LOW && lastBtnState[i] == HIGH) {
            if (millis() - lastBtnPress[i] > DEBOUNCE) {
                lastBtnPress[i] = millis();
                if (i != 4 || !centerHeldForSwitch) { // CENTER tratado separadamente se for long-press
                    handleButtonPress(i);
                }
            }
        }
        lastBtnState[i] = reading;
    }

    // Atualizar display
    updateDisplay();

    delay(5);
}
