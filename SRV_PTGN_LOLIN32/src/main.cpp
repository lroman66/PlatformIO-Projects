/*
  Irrigation controller for up to 8 zones (relays) with per-zone scheduling, built on WEMOS LOLIN32 (ESP32) and PCF8574 I2C relay modules.

  Features:
    - AsyncWebServer
    - OTA firmware via Update.h (GET /ota, POST /update)
    - DS3231 + periodic NTP resync
    - 8 relays over I2C (PCF8574)
    - Per-relay schedule (single start+duration) + selectable weekdays stored in SPIFFS
    - HTML+JS client shows RTC time and relay states + scheduler
    - Login via HTTP Basic Auth for UI/API/OTA
    - BME280 sensor (temp/humidity/pressure) + soil moisture (capacitive, analog)
    - RGB LED for WiFi status (blue=connecting, green=connected, off=error)
    - WiFiManager for easy network setup + captive portal (hold GPIO13 for more than 3s at BOOT to reset WiFi settings)

*/

#include <WiFi.h>
#include <Wire.h>
#include <LittleFS.h>

#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <lwip/dns.h>
#include <esp_partition.h>
#include <esp_flash.h>

#include <RTClib.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>
#include <ArduinoJson.h>

// Forward declarations to avoid Arduino prototype edge cases
String isoTimeNow();
enum class NetLedState;
static void relayLogAddSysEvent(const char* src, const char* noteText);
#include <Update.h>
#include <time.h>
#include <math.h>
#include <Ticker.h>
#include <mbedtls/base64.h>
#include <ESPmDNS.h>

#include "RelayControl.h"
#include "RelaySchedule.h"

// ===================== mDNS =====================
// Hostname anuntat in retea (tool-uri de scanare LAN vor vedea "irigarewemos" / "irigarewemos.local")
static const char* MDNS_HOSTNAME = "irigarewemos";

static void mdnsStart() {
    MDNS.end();
    if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("http", "tcp", 80);
        Serial.printf("[mDNS] Anuntat ca: %s.local  (http://%s.local/)\n",
                      MDNS_HOSTNAME, MDNS_HOSTNAME);
    } else {
        Serial.println(F("[mDNS] MDNS.begin() esuat."));
    }
    // NetBIOS — vizibil in Advanced IP Scanner, Angry IP Scanner, Windows Explorer retea
    // NBNS.begin(MDNS_HOSTNAME);  // necesita ESPNetBIOS — disponibil doar in unele versiuni de core
}

Ticker otaReboot;

#define OTA_REQUIRE_AUTH 1

static inline bool checkAuth(AsyncWebServerRequest* request);

static bool otaAuthOk(AsyncWebServerRequest* request) {
    return !OTA_REQUIRE_AUTH || checkAuth(request);
}

// ===================== AUTH =====================
#define USE_BASIC_AUTH 1
// If set to 1, /update (firmware upload) is allowed without authentication (useful for Arduino IDE remote upload).

static const char* AUTH_USER = "admin";
static const char* AUTH_PASS_DEFAULT = "admin123"; // initial / reset value (hardcoded)
static const char* AUTH_FILE = "/auth.json";       // stored in SPIFFS

static String g_authPass = AUTH_PASS_DEFAULT;

static bool _loadOneAuthFile(const char* path) {
    if (!LittleFS.exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f || f.size() == 0) { f.close(); return false; }
    String s = f.readString();
    f.close();
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, s);
    if (err) return false;
    const char* p = doc["pass"];
    if (p && strlen(p) > 0) {
        g_authPass = String(p);
        return true;
    }
    return false;
}

static bool _writeAuthFile(const char* path, const String& newPass) {
    StaticJsonDocument<256> doc;
    doc["user"] = AUTH_USER;
    doc["pass"] = newPass;
    String json;
    if (serializeJson(doc, json) == 0) return false;
    File f = LittleFS.open(path, "w");
    if (!f) return false;
    size_t written = f.print(json);
    f.flush();
    f.close();
    return (written == json.length());
}

static void loadAuthFromSPIFFS() {
    // Try primary file first; fall back to backup.
    if (_loadOneAuthFile(AUTH_FILE)) return;

    String bak = String(AUTH_FILE) + ".bak";
    if (_loadOneAuthFile(bak.c_str())) {
        Serial.println("[Auth] Restored from backup — re-saving primary...");
        _writeAuthFile(AUTH_FILE, g_authPass);
        return;
    }
    g_authPass = AUTH_PASS_DEFAULT;
}

static bool saveAuthToSPIFFS(const String& newPass) {
    // 1. Write backup first — if power is lost during primary write, backup is safe.
    String bak = String(AUTH_FILE) + ".bak";
    _writeAuthFile(bak.c_str(), newPass);

    // 2. Write primary file.
    bool ok = _writeAuthFile(AUTH_FILE, newPass);
    if (!ok) Serial.printf("[Auth] WARN: failed to write %s\n", AUTH_FILE);
    if (ok) g_authPass = newPass;
    return ok;
}

static void resetAuthToDefault() {
    if (LittleFS.exists(AUTH_FILE)) LittleFS.remove(AUTH_FILE);
    String bak = String(AUTH_FILE) + ".bak";
    if (LittleFS.exists(bak.c_str())) LittleFS.remove(bak.c_str());
    g_authPass = AUTH_PASS_DEFAULT;
}


// ===================== RGB LED (WiFi status) =====================
// LOLIN32 suggested pins: 25(R),26(G),27(B). Change if needed.
// Simple ON/OFF drive (no PWM) for maximum compatibility.
// If your RGB LED is common-anode (VCC common), set RGB_COMMON_ANODE = true.
#define LED_R_PIN 25
#define LED_G_PIN 26
#define LED_B_PIN 27

// If your RGB LED is common-anode (VCC common), set to true (signals are inverted).
#define RGB_COMMON_ANODE false

// Some 3-channel RGB modules are wired in BGR/GRB order. If colors are wrong, adjust these.
// These map logical R/G/B to the physical pins above.
#define RGB_MAP_R_PIN LED_B_PIN  // unused (red channel not wired/working)
#define RGB_MAP_G_PIN LED_R_PIN  // GPIO25 lights GREEN on your wiring
#define RGB_MAP_B_PIN LED_G_PIN  // GPIO26 lights BLUE on your wiring

enum class NetLedState { FAIL, CONNECTING, NO_CREDENTIALS, CAPTIVE_PORTAL, OK };
static NetLedState netLedState = NetLedState::CONNECTING;
static bool netBlinkPhase = false;
static uint32_t netBlinkLastMs = 0;
static Ticker netLedTicker;
static bool netBlinkRunning = false;

static inline uint8_t rgbPol(bool on) { return RGB_COMMON_ANODE ? (on ? LOW : HIGH) : (on ? HIGH : LOW); }

static void rgbWrite(uint8_t r, uint8_t g, uint8_t b) {
    digitalWrite(RGB_MAP_R_PIN, rgbPol(r > 0));
    digitalWrite(RGB_MAP_G_PIN, rgbPol(g > 0));
    digitalWrite(RGB_MAP_B_PIN, rgbPol(b > 0));
}

static void rgbSetup() {
    pinMode(RGB_MAP_R_PIN, OUTPUT);
    pinMode(RGB_MAP_G_PIN, OUTPUT);
    pinMode(RGB_MAP_B_PIN, OUTPUT);
    rgbWrite(0, 0, 0);
}

// Forward declarations (defined below)
static void startNetLedBlink();
static void stopNetLedBlink();

static void setNetLedState(NetLedState s) {
    netLedState = s;
    if (s == NetLedState::FAIL) {
        stopNetLedBlink(); netBlinkRunning = false;
        rgbWrite(0, 0, 0);
    }
    else if (s == NetLedState::OK) {
        stopNetLedBlink(); netBlinkRunning = false;
        rgbWrite(0, 255, 0);
    }
    else {
        // CONNECTING / NO_CREDENTIALS / CAPTIVE_PORTAL: blink routine
        // Reset always so netLedTick() re-attaches ticker with correct interval
        stopNetLedBlink(); netBlinkRunning = false;
        netBlinkPhase = false;
        netBlinkLastMs = 0;
        rgbWrite(0, 0, 0);
    }
}


static void startNetLedBlink() {
    netLedTicker.detach();
    // CAPTIVE_PORTAL: 250ms; NO_CREDENTIALS: 225ms; CONNECTING: 450ms
    uint32_t intervalMs = (netLedState == NetLedState::CAPTIVE_PORTAL)  ? 250 :
                          (netLedState == NetLedState::NO_CREDENTIALS)   ? 225 : 450;
    netLedTicker.attach_ms(intervalMs, []() {
        if (netLedState != NetLedState::CONNECTING &&
            netLedState != NetLedState::NO_CREDENTIALS &&
            netLedState != NetLedState::CAPTIVE_PORTAL) return;
        netBlinkPhase = !netBlinkPhase;
        if (netBlinkPhase) rgbWrite(0, 0, 255);
        else rgbWrite(0, 0, 0);
    });
}
static void stopNetLedBlink() {
    netLedTicker.detach();
}

// Blink BLUE while connecting (called from loop + also used during blocking autoConnect)

static void netLedTick() {
    // Keep a loop-based fallback for cases where Ticker is not running.
    if (netLedState == NetLedState::CONNECTING ||
        netLedState == NetLedState::NO_CREDENTIALS ||
        netLedState == NetLedState::CAPTIVE_PORTAL) {
        if (!netBlinkRunning) { startNetLedBlink(); netBlinkRunning = true; }
    }
    else {
        if (netBlinkRunning) { stopNetLedBlink(); netBlinkRunning = false; }
    }
}

#define I2C_SDA 21

#define I2C_SCL 22
// ===================== WiFiManager custom (fara biblioteci externe) =====================
// Bazat pe implementarea din WIFIMGR_WEMOS_LOLIN32 — foloseste doar WiFi.h, WebServer.h,
// DNSServer.h, Preferences.h (incluse in esp32 core, fara dependinte externe).

static const char* AP_NAME           = "IRIGAREWEMOS";       // SSID portal captiv
static const char* AP_PASS_CFG       = "Config123!";    // parola portal captiv
static const char* NVS_WIFI_NS       = "wificfg";       // namespace Preferences
static const uint32_t PORTAL_TIMEOUT_SEC = 120;
static const uint32_t WIFI_CONN_TIMEOUT_MS = 15000;
#define WIFICFG_DNS_PORT  53
#define WIFICFG_AP_CHANNEL  6
#define WIFICFG_AP_MAX_CONN 4

// Server HTTP separat (TCP raw via WiFiServer) folosit NUMAI in modul AP (portal captiv).
// Evita conflictele de namespace HTTP_GET/HTTP_POST cu ESPAsyncWebServer.
// In modul STA se foloseste AsyncWebServer-ul principal al aplicatiei.
static WiFiServer apTcpServer(80);
static DNSServer  apDns;
static Preferences wifiPrefs;

enum class WifiMgrMode { NONE, AP, STA };
static WifiMgrMode wifiMgrMode = WifiMgrMode::NONE;

// Scan async pentru portalul captiv
enum WifiScanState { WSCAN_IDLE, WSCAN_RUNNING, WSCAN_DONE };
static WifiScanState wScanState  = WSCAN_IDLE;
static String        wScanCache  = "[]";
static uint32_t      wLastScanAt = 0;
static const uint32_t WSCAN_AUTO_MS = 45000;

// Flag conectare deferred (setat din handler HTTP, executat in loop)
static volatile bool wPendingConnect = false;
static volatile bool ntpResyncNeeded = false;
static uint32_t portalStartMs = 0;
static String wPendingSsid, wPendingPass;
static String wPendingIp, wPendingGw, wPendingSn, wPendingDns1, wPendingDns2;
static bool   wPendingStatic = false;

// ===================== IP STATIC (configurat din UI, stocat in SPIFFS) =====================
// Nu exista valori hardcodate. Configuratia se seteaza din interfata web (sectiunea Administrare)
// si se salveaza in /net.json. La boot, ESP32 citeste fisierul si aplica WiFi.config().
// Daca fisierul lipseste sau staticEnabled=false, se foloseste DHCP (comportament implicit).
static const char* NET_FILE = "/net.json";

struct NetConfig {
    bool   staticEnabled = false;
    String ip      = "";
    String gateway = "";
    String subnet  = "255.255.255.0";
    String dns1    = "8.8.8.8";
    String dns2    = "8.8.4.4";
};
static NetConfig g_netCfg;

static bool _loadOneNetFile(const char* path) {
    if (!LittleFS.exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f || f.size() == 0) { f.close(); return false; }
    StaticJsonDocument<512> doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return false;
    g_netCfg.staticEnabled = doc["staticEnabled"] | false;
    g_netCfg.ip      = doc["ip"]      | "";
    g_netCfg.gateway = doc["gateway"] | "";
    g_netCfg.subnet  = doc["subnet"]  | "255.255.255.0";
    g_netCfg.dns1    = doc["dns1"]    | "8.8.8.8";
    g_netCfg.dns2    = doc["dns2"]    | "8.8.4.4";
    return true;
}

// Write net config to a single file. Returns true on success.
static bool _writeNetFile(const char* path) {
    StaticJsonDocument<512> doc;
    doc["staticEnabled"] = g_netCfg.staticEnabled;
    doc["ip"]      = g_netCfg.ip;
    doc["gateway"] = g_netCfg.gateway;
    doc["subnet"]  = g_netCfg.subnet;
    doc["dns1"]    = g_netCfg.dns1;
    doc["dns2"]    = g_netCfg.dns2;
    String json;
    if (serializeJson(doc, json) == 0) return false;
    File f = LittleFS.open(path, "w");
    if (!f) return false;
    size_t written = f.print(json);
    f.flush();
    f.close();
    return (written == json.length());
}

static bool loadNetConfigFromSPIFFS() {
    // Try primary file first; fall back to backup.
    if (_loadOneNetFile(NET_FILE)) return true;

    String bak = String(NET_FILE) + ".bak";
    Serial.printf("[Net] Primary %s failed, trying backup %s\n", NET_FILE, bak.c_str());
    if (_loadOneNetFile(bak.c_str())) {
        Serial.println("[Net] Restored from backup — re-saving primary...");
        _writeNetFile(NET_FILE);
        return true;
    }
    return false;
}

static bool saveNetConfigToSPIFFS() {
    // 1. Write backup first — if power is lost during primary write, backup is safe.
    String bak = String(NET_FILE) + ".bak";
    _writeNetFile(bak.c_str());

    // 2. Write primary file.
    bool ok = _writeNetFile(NET_FILE);
    if (!ok) Serial.printf("[Net] WARN: failed to write %s\n", NET_FILE);
    return ok;
}

static bool parseIP(const String& s, IPAddress& out) {
    return out.fromString(s);
}

// Button to reset WiFi settings (hold)
#define WIFI_RESET_PIN 13  // GPIO13 is a convenient pin with a built-in pull-up on LOLIN32
#define WIFI_RESET_HOLD_MS 3000

// ===================== TIME (NTP) =====================
static const char* NTP_SERVER_1 = "pool.ntp.org";
static const char* NTP_SERVER_2 = "time.nist.gov";
static const char* TZ_INFO = "EET-2EEST,M3.5.0/3,M10.5.0/4"; // Europe/Bucharest
static const uint32_t NTP_RESYNC_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL;
uint32_t lastNtpResync = 0;

// ===================== TIMESTAMP PERSISTENTA (/last_ts.json) =====================
static const char* LAST_TS_FILE = "/last_ts.json";
static uint32_t lastTsSaveMs = 0;
static const uint32_t TS_SAVE_INTERVAL_MS = 60UL * 1000UL; // 1 minut
static const char* MONTH_ABBR[12] = {"Ian","Feb","Mar","Apr","Mai","Iun","Iul","Aug","Sep","Oct","Nov","Dec"};

// ===================== WiFi RECONECTARE (non-blocking, FreeRTOS task) =====================
// Task-ul ruleaza in fundal si incearca reconectarea la fiecare WIFI_RETRY_INTERVAL_MS.
// Loop-ul principal (programarile de relee) continua sa functioneze indiferent de starea WiFi.
static const uint32_t WIFI_RETRY_INTERVAL_MS = 30000; // verifica la fiecare 30s
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000; // timeout per tentativa de reconectare
static TaskHandle_t wifiReconnectTaskHandle = nullptr;
// Forward declarations — implementarile sunt definite mai jos
static bool wifiMgrConnectSTA(const String& ssid, const String& pass);
bool syncFromNtpToSystem();
void setRtcFromSystemTime();

static void wifiReconnectTask(void* pvParameters) {
    // Citim credentialele o singura data la pornirea task-ului
    // (sunt stabile in NVS pe toata durata de functionare)
    wifiPrefs.begin(NVS_WIFI_NS, true);
    String savedSsid = wifiPrefs.getString("ssid", "");
    String savedPass = wifiPrefs.getString("pass", "");
    wifiPrefs.end();

    for (;;) {
        vTaskDelay(WIFI_RETRY_INTERVAL_MS / portTICK_PERIOD_MS);

        if (WiFi.status() == WL_CONNECTED) {
            if (ntpResyncNeeded) {
                ntpResyncNeeded = false;
                if (syncFromNtpToSystem()) setRtcFromSystemTime();
            }
            continue;
        }

        if (savedSsid.length() == 0) {
            Serial.println("[WiFi] Nicio retea salvata. Nu se reconecteaza.");
            continue;
        }

        Serial.println("[WiFi] Conexiune pierduta. Se incearca reconectarea...");
        setNetLedState(NetLedState::CONNECTING);

        // Folosim wifiMgrConnectSTA care reaaplica corect WiFi.config() (IP static)
        // inainte de WiFi.begin() — WiFi.reconnect() ignora WiFi.config()
        bool ok = wifiMgrConnectSTA(savedSsid, savedPass);
        if (ok) {
            Serial.printf("[WiFi] Reconectat. IP: %s\n", WiFi.localIP().toString().c_str());
            setNetLedState(NetLedState::OK);
            char wifiNote[64];
            snprintf(wifiNote, sizeof(wifiNote), "WiFi reconectat: %s", WiFi.localIP().toString().c_str());
            relayLogAddSysEvent("wifi", wifiNote);
        } else {
            Serial.println("[WiFi] Reconectare esuata. Se reincearca mai tarziu...");
            setNetLedState(NetLedState::FAIL);
        }
    }
}

// ===================== Web server port =====================
static const uint16_t HTTP_PORT = 80;
AsyncWebServer server(HTTP_PORT);

// DNSServer dns; — folosit de WiFiManager custom (apDns) in modul AP

// ===================== RTC =====================
RTC_DS3231 rtc;

// ===================== BME280 (I2C) =====================
Adafruit_BME280 bme;
static bool bmeOk = false;
static float bmeTempC = NAN;
static float bmeHumPct = NAN;
static float bmePressHpa = NAN;
static uint32_t lastBmeReadMs = 0;

static void bmeInit() {
    // Common I2C addresses are 0x76 and 0x77.
    bmeOk = bme.begin(0x76);
    if (!bmeOk) bmeOk = bme.begin(0x77);
}

static void bmeTick() {
    // Refresh every 2 seconds (enough for UI).
    const uint32_t nowMs = millis();
    if (!bmeOk) return;
    if (lastBmeReadMs != 0 && (nowMs - lastBmeReadMs < 2000)) return;
    lastBmeReadMs = nowMs;

    bmeTempC = bme.readTemperature();               // °C
    bmeHumPct = bme.readHumidity();                 // %
    bmePressHpa = bme.readPressure() / 100.0f;      // Pa -> hPa
}




// ===================== SOIL MOISTURE (Capacitive v2.0, analog) =====================
// Recommended: connect sensor AO -> GPIO35 (ADC1_CH7), VCC -> 3V3, GND -> GND.
// NOTE: The capacitive sensor output is analog; calibrate DRY/WET values for your soil/sensor.
static const int SOIL_PIN = 35; // ADC1_CH7 (input only)

// Calibration (raw ADC counts 0..4095). Typical values (must be tuned):
//   - DRY  ~ 3000-3600 (air)
//   - WET  ~ 1200-2000 (water)
static const int SOIL_DRY_RAW = 3300;
static const int SOIL_WET_RAW = 1500;

static bool soilOk = true;
static uint16_t soilRaw = 0;
static float soilPct = NAN;      // 0..100
static float soilVolt = NAN;     // approx
static uint32_t lastSoilReadMs = 0;

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void soilInit() {
    // ESP32 Arduino core: set ADC to full range.
    analogReadResolution(12);
    analogSetPinAttenuation(SOIL_PIN, ADC_11db); // up to ~3.3V
    pinMode(SOIL_PIN, INPUT);
}

static void soilTick() {
    const uint32_t nowMs = millis();
    if (lastSoilReadMs != 0 && (nowMs - lastSoilReadMs < 1000)) return; // 1 Hz
    lastSoilReadMs = nowMs;

    // Simple oversampling to reduce noise
    uint32_t sum = 0;
    const uint8_t N = 8;
    for (uint8_t i = 0; i < N; i++) {
        sum += (uint32_t)analogRead(SOIL_PIN);
        delay(2);
    }
    soilRaw = (uint16_t)(sum / N);

    // Map raw ADC counts to % moisture (0=very dry, 100=very wet)
    const float dry = (float)SOIL_DRY_RAW;
    const float wet = (float)SOIL_WET_RAW;
    float pct;
    if (fabsf(dry - wet) < 1.0f) {
        pct = NAN;
        soilOk = false;
    }
    else {
        pct = (dry - (float)soilRaw) * 100.0f / (dry - wet);
        pct = clampf(pct, 0.0f, 100.0f);
        soilOk = true;
    }

    // Low-pass filter for UI stability
    if (!isfinite(soilPct)) soilPct = pct;
    else soilPct = 0.80f * soilPct + 0.20f * pct;

    // Approximate voltage (ADC non-linear, but useful for debugging)
    soilVolt = 3.3f * ((float)soilRaw / 4095.0f);
}

// ===================== RELAYS (8 ch over I2C) =====================
static const uint8_t RELAY_ADDR = 0x27; // relays 0..7 (PCF8574)
static const bool RELAY_ACTIVE_LOW = true;

// Separate I2C expander (PCF8574) dedicated for 8 status LEDs (one LED per relay).
// IMPORTANT wiring note (recommended, low EMI):
//   - Use the PCF8574 pins to SINK current: LED anode -> +3.3V through resistor (e.g., 330..1k), LED cathode -> PCF8574 Px.
//   - With this wiring, LED is ON when the expander output is LOW -> set LED_ACTIVE_LOW = true.
// If your wiring is opposite (PCF pin sources current), set LED_ACTIVE_LOW = false.
static const uint8_t LED_ADDR = 0x20; // choose an address different than RELAY_ADDR (0x20..0x27 for PCF8574)
static const bool LED_ACTIVE_LOW = true;

static const uint8_t RELAY_COUNT = 8;
RelayControl relays(RELAY_ADDR, RELAY_ACTIVE_LOW, RELAY_COUNT);
RelayControl relayLeds(LED_ADDR, LED_ACTIVE_LOW, RELAY_COUNT);

// Mutex pentru accesul concurent la magistrala I2C (Wire) intre Core 0 (AsyncTCP/HTTP)
// si Core 1 (loop). Wire nu este thread-safe pe ESP32 — fara mutex, rtc.now() apelat
// simultan de bucla de scheduling (core 1) si de handler-ul /api/status (core 0, la 2s)
// poate returna valori corupte, cauzand opriri nejustificate ale releelor.
static SemaphoreHandle_t g_i2cMutex = nullptr;

// Citire RTC protejata de mutex — folositi in locul rtc.now() oriunde.
static DateTime rtcNowSafe() {
    if (!g_i2cMutex) return rtc.now();
    xSemaphoreTake(g_i2cMutex, portMAX_DELAY);
    DateTime dt = rtc.now();
    xSemaphoreGive(g_i2cMutex);
    return dt;
}

static inline void setRelayWithLed(uint8_t relayIndex, bool on) {
    // Keep relay and its corresponding LED in sync (I2C — protejat de mutex)
    if (g_i2cMutex) xSemaphoreTake(g_i2cMutex, portMAX_DELAY);
    relays.set(relayIndex, on);
    relayLeds.set(relayIndex, on);
    if (g_i2cMutex) xSemaphoreGive(g_i2cMutex);
}


static inline void syncAllRelayLeds() {
    for (uint8_t r = 0; r < RELAY_COUNT; r++) {
        bool on = relays.get(r);
        if (relayLeds.get(r) != on) relayLeds.set(r, on);
    }
}
RelaySchedule schedules(RELAY_COUNT);

// Manual override: any manual ON/OFF command from the HTML client takes precedence over the schedule.
// The schedule remains configured/stored, but it will NOT affect the relay state until the user switches it back to AUTO.
static bool manualOverride[RELAY_COUNT]; // true => schedule will NOT modify this relay
static bool manualState[RELAY_COUNT];    // desired state while in manual override
static uint32_t manualEndTime[RELAY_COUNT]; // Unix timestamp expirare timer; 0 = fara timer

static const char* SCHEDULE_FILE = "/schedule.json"; // SPIFFS
static const char* MANUAL_FILE = "/manual_override.json"; // SPIFFS
static const char* LOG_FILE = "/relay_log.json"; // SPIFFS

// ===================== RELAY EVENT LOG =====================
#define RELAY_LOG_MAX 200
struct RelayLogEntry {
    char ts[20];    // "YYYY-MM-DD HH:MM:SS"
    uint8_t id;
    bool on;
    char src[10];   // "manual", "auto", "schedule", "note"
    char note[64];  // free-text note (empty for relay events)
};
static RelayLogEntry relayLogBuf[RELAY_LOG_MAX];
static int relayLogCount = 0;   // entries stored (capped at RELAY_LOG_MAX)
static int relayLogWrite = 0;   // next write position (circular)
// Setat true daca parsarea a esuat cu NoMemory — disk-ul are date mai recente decat RAM-ul.
// Previne suprascrierea fisierului cu un log gol/partial dupa un boot.
static bool relayLogDiskNewer = false;

static bool _writeLogFile(const char* path) {
    // Nu suprascrie daca stim ca disk-ul are date mai noi decat RAM-ul (NoMemory la load).
    if (relayLogDiskNewer) {
        Serial.printf("[Log] SKIP write %s — disk are date mai recente (NoMemory la load)\n", path);
        return false;
    }
    String json;
    json.reserve(relayLogCount * 70 + 4);
    json += "[";
    for (int i = 0; i < relayLogCount; i++) {
        int idx = ((relayLogWrite - relayLogCount + i) + RELAY_LOG_MAX) % RELAY_LOG_MAX;
        const RelayLogEntry& e = relayLogBuf[idx];
        if (i > 0) json += ",";
        char buf[256];
        if (e.note[0]) {
            snprintf(buf, sizeof(buf),
                     "{\"ts\":\"%s\",\"id\":%d,\"on\":%s,\"src\":\"%s\",\"note\":\"%s\"}",
                     e.ts, (int)e.id, e.on ? "true" : "false", e.src, e.note);
        } else {
            snprintf(buf, sizeof(buf),
                     "{\"ts\":\"%s\",\"id\":%d,\"on\":%s,\"src\":\"%s\"}",
                     e.ts, (int)e.id, e.on ? "true" : "false", e.src);
        }
        json += buf;
    }
    json += "]";
    File f = LittleFS.open(path, "w");
    if (!f) { Serial.printf("[Log] EROARE: nu pot deschide %s pentru scriere\n", path); return false; }
    size_t written = f.print(json);
    f.flush();
    f.close();
    if (written != json.length()) {
        Serial.printf("[Log] EROARE scriere %s: scris %u din %u bytes\n", path, (unsigned)written, (unsigned)json.length());
        return false;
    }
    return true;
}

static void saveLogToSPIFFS() {
    // Write backup first, then primary (same pattern as other files)
    String bak = String(LOG_FILE) + ".bak";
    _writeLogFile(bak.c_str());
    _writeLogFile(LOG_FILE);
}

static bool _loadOneLogFile(const char* path) {
    if (!LittleFS.exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f || f.size() == 0) { if (f) f.close(); return false; }
    // 200 intrari * ~120 bytes/intrare + overhead ArduinoJson v6 ~20KB = ~40KB total
    DynamicJsonDocument doc(40960);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {
        if (err == DeserializationError::NoMemory) {
            // Fisierul exista si are date valide dar nu incape in DynamicJsonDocument.
            // Seteaza flagul de protectie: _writeLogFile va refuza sa suprascrie disk-ul.
            relayLogDiskNewer = true;
            Serial.printf("[Log] WARN: %s prea mare pentru DynamicJsonDocument (NoMemory) — date pastrate pe disk, RAM gol\n", path);
        }
        return false;
    }
    JsonArray arr = doc.as<JsonArray>();
    if (arr.isNull()) return false;
    relayLogCount = 0;
    relayLogWrite = 0;
    for (JsonObject obj : arr) {
        if (relayLogCount >= RELAY_LOG_MAX) break;
        RelayLogEntry& e = relayLogBuf[relayLogWrite];
        const char* ts  = obj["ts"]  | "";
        const char* src = obj["src"] | "";
        strncpy(e.ts,  ts,  sizeof(e.ts)  - 1); e.ts[sizeof(e.ts)-1]   = '\0';
        strncpy(e.src, src, sizeof(e.src) - 1); e.src[sizeof(e.src)-1] = '\0';
        e.id = (uint8_t)(obj["id"] | 0);
        e.on = obj["on"] | false;
        const char* note = obj["note"] | "";
        strncpy(e.note, note, sizeof(e.note) - 1); e.note[sizeof(e.note)-1] = '\0';
        relayLogWrite = (relayLogWrite + 1) % RELAY_LOG_MAX;
        relayLogCount++;
    }
    relayLogDiskNewer = false;  // incarcare reusita — disk-ul si RAM-ul sunt sincronizate
    return true;
}

static void loadLogFromSPIFFS() {
    if (_loadOneLogFile(LOG_FILE)) return;
    String bak = String(LOG_FILE) + ".bak";
    if (_loadOneLogFile(bak.c_str())) {
        Serial.println("[Log] Restored from backup — re-saving primary...");
        _writeLogFile(LOG_FILE);
    }
}

static void relayLogAdd(uint8_t id, bool on, const char* src) {
    DateTime now = rtcNowSafe();
    RelayLogEntry& e = relayLogBuf[relayLogWrite];
    snprintf(e.ts, sizeof(e.ts), "%04d-%02d-%02d %02d:%02d:%02d",
             now.year(), now.month(), now.day(),
             now.hour(), now.minute(), now.second());
    e.id = id;
    e.on = on;
    strncpy(e.src, src, sizeof(e.src) - 1);
    e.src[sizeof(e.src) - 1] = '\0';
    e.note[0] = '\0';
    relayLogWrite = (relayLogWrite + 1) % RELAY_LOG_MAX;
    if (relayLogCount < RELAY_LOG_MAX) relayLogCount++;
    saveLogToSPIFFS();
}

static void relayLogAddNote(const char* noteText) {
    DateTime now = rtcNowSafe();
    RelayLogEntry& e = relayLogBuf[relayLogWrite];
    snprintf(e.ts, sizeof(e.ts), "%04d-%02d-%02d %02d:%02d:%02d",
             now.year(), now.month(), now.day(),
             now.hour(), now.minute(), now.second());
    e.id = 0xFF;
    e.on = false;
    strncpy(e.src, "note", sizeof(e.src) - 1);
    e.src[sizeof(e.src) - 1] = '\0';
    strncpy(e.note, noteText, sizeof(e.note) - 1);
    e.note[sizeof(e.note) - 1] = '\0';
    relayLogWrite = (relayLogWrite + 1) % RELAY_LOG_MAX;
    if (relayLogCount < RELAY_LOG_MAX) relayLogCount++;
    saveLogToSPIFFS();
}

// Adauga o intrare de sistem in jurnal (boot, wifi, ota) cu src personalizat.
static void relayLogAddSysEvent(const char* src, const char* noteText) {
    DateTime now = rtcNowSafe();
    RelayLogEntry& e = relayLogBuf[relayLogWrite];
    snprintf(e.ts, sizeof(e.ts), "%04d-%02d-%02d %02d:%02d:%02d",
             now.year(), now.month(), now.day(),
             now.hour(), now.minute(), now.second());
    e.id = 0xFF;
    e.on = false;
    strncpy(e.src, src, sizeof(e.src) - 1);
    e.src[sizeof(e.src) - 1] = '\0';
    strncpy(e.note, noteText, sizeof(e.note) - 1);
    e.note[sizeof(e.note) - 1] = '\0';
    relayLogWrite = (relayLogWrite + 1) % RELAY_LOG_MAX;
    if (relayLogCount < RELAY_LOG_MAX) relayLogCount++;
    saveLogToSPIFFS();
}


// ===================== UI HTML =====================

const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8"/>
  <meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover"/>
  <title>IRIGARE WEMOS</title>
  <style>
/* ══ DESIGN TOKENS — Industrial Dark (Flutter parity) ══ */
:root {
  --bg0: #0A0E13;
  --bg1: #111820;
  --bg2: #182030;
  --bg3: #1E2A3A;
  --green: #00E676;
  --green-dark: #00C853;
  --green-dim: #1A3D2B;
  --amber: #FFAB00;
  --amber-dim: #3D2A00;
  --red: #FF1744;
  --red-dim: #3D0A12;
  --blue: #00B0FF;
  --blue-dim: #002244;
  --text-primary: #E8F0E9;
  --text-secondary: #7A9080;
  --text-dim: #3D5040;
  --border: #1E3028;
  --border-bright: #2A4A38;
  --radius: 14px;
  --radius-sm: 10px;
}
*{box-sizing:border-box;margin:0;padding:0}
body{
  font-family: -apple-system, 'Segoe UI', system-ui, sans-serif;
  background: var(--bg0);
  color: var(--text-primary);
  min-height: 100vh;
  line-height: 1.4;
}
a{color: var(--green); text-decoration: none}

/* ══ APP SHELL ══ */
.appbar{
  position: sticky; top: 0; z-index: 100;
  background: var(--bg1);
  border-bottom: 1px solid var(--border);
  display: flex; align-items: center; gap: 12px;
  padding: 10px 16px;
}
.appbar-logo{
  width: 32px; height: 32px; flex-shrink: 0;
  border-radius: 8px; display: flex; align-items: center; justify-content: center;
  background: var(--green-dim);
  border: 1px solid rgba(0,230,118,.3);
  font-size: 16px;
}
.appbar-title{
  font-size: 18px; font-weight: 900; letter-spacing: 3px; color: var(--text-primary);
  flex: 1;
}
.appbar-actions{
  display: flex; align-items: center; gap: 6px;
}
.icon-btn{
  width: 36px; height: 36px; border-radius: 8px; border: none; cursor: pointer;
  background: transparent; color: var(--text-secondary);
  font-size: 16px; display: flex; align-items: center; justify-content: center;
  transition: background .15s, color .15s;
}
.icon-btn:hover{ background: var(--bg2); color: var(--text-primary); }
.update-time{
  font-size: 13px; font-family: -apple-system,'Segoe UI',system-ui,sans-serif; font-weight: 900; letter-spacing: .5px; color: var(--text-primary);
  padding: 4px 8px;
}

/* ══ TAB BAR ══ */
.tabbar{
  background: var(--bg1);
  border-bottom: 1px solid var(--border);
  padding: 10px 16px;
  display: flex; gap: 8px;
}
.tab-btn{
  flex: 1; padding: 10px 6px; border: none; cursor: pointer; border-radius: 10px;
  background: transparent; border: 1px solid transparent;
  color: var(--text-secondary);
  font-size: 9px; font-weight: 800; letter-spacing: 1.2px;
  display: flex; flex-direction: column; align-items: center; gap: 3px;
  transition: background .2s, color .2s, border-color .2s;
}
.tab-btn svg{ width: 18px; height: 18px; }
.tab-btn.active{
  background: var(--green-dim);
  border-color: rgba(0,230,118,.4);
  color: var(--green);
}

/* ══ MAIN CONTENT ══ */
.main{ max-width: 960px; margin: 0 auto; }
.tab-content{ display: none; padding: 16px; }
.tab-content.active{ display: block; }

/* ══ PANEL / CARD ══ */
.panel{
  background: var(--bg1);
  border: 1px solid var(--border);
  border-radius: var(--radius);
  padding: 16px;
}
.panel + .panel{ margin-top: 12px; }

.section-label{
  font-size: 11px; font-weight: 700; letter-spacing: 1.8px;
  color: var(--text-secondary); text-transform: uppercase;
  display: flex; align-items: center; gap: 6px;
  margin-bottom: 10px;
}
.section-label svg{ width: 14px; height: 14px; color: var(--green); flex-shrink: 0; }

/* ══ STATUS TAB — row layout ══ */
.row2{ display: grid; grid-template-columns: 1fr 1fr; gap: 12px; }
@media(max-width:500px){ .row2{ grid-template-columns: 1fr; } }

.mono-val{
  font-family: monospace;
  font-size: 18px; font-weight: 900;
  color: var(--text-primary);
}
.mono-val.lg{ font-size: 24px; }
.sub-val{ font-size: 13px; font-family: monospace; color: var(--text-secondary); }

/* ══ STATUS PILL ══ */
.status-pill{
  display: inline-flex; align-items: center; gap: 6px;
  padding: 4px 10px; border-radius: 6px;
  font-size: 11px; font-weight: 800; letter-spacing: .8px;
}
.dot{ width: 6px; height: 6px; border-radius: 50%; flex-shrink: 0; }

/* ══ WIFI METER ══ */
.wifi-meter{ display: flex; align-items: flex-end; gap: 4px; height: 28px; }
.wifi-bar{
  width: 8px; border-radius: 3px;
  background: var(--bg3);
  transition: background .3s;
}
.wifi-bar.active{ box-shadow: 0 0 6px currentColor; }

/* ══ METRIC TILES ══ */
.metrics-row{ display: flex; gap: 0; }
.metric-tile{
  flex: 1; display: flex; flex-direction: column; align-items: center; gap: 5px;
  padding: 8px 4px;
}
.metric-icon{ font-size: 20px; }
.metric-val{ font-size: 22px; font-weight: 900; font-family: monospace; }
.metric-unit{ font-size: 11px; color: var(--text-secondary); }
.metric-lbl{ font-size: 10px; letter-spacing: 1px; color: var(--text-secondary); }

/* ══ RELAY STATUS DOTS (Status tab) ══ */
.relay-dots{ display: flex; flex-wrap: wrap; gap: 8px; }
.relay-dot{
  width: 38px; height: 38px; border-radius: 8px; display: flex; align-items: center;
  justify-content: center; position: relative;
  background: var(--bg3); border: 1px solid var(--border);
  font-size: 13px; font-weight: 900; color: var(--text-dim);
  transition: background .25s, border-color .25s, box-shadow .25s;
}
.relay-dot.on{
  background: var(--green-dim); border-color: rgba(0,230,118,.6);
  color: var(--green); box-shadow: 0 0 8px rgba(0,230,118,.3);
}
.relay-dot .manual-dot{
  position: absolute; top: 2px; right: 2px;
  width: 6px; height: 6px; border-radius: 50%; background: var(--amber);
  display: none;
}
.relay-dot.manual .manual-dot{ display: block; }

/* ══ CONTROL TAB ══ */
.summary-bar{
  display: flex; align-items: center;
  padding: 12px 16px; gap: 12px;
}
.active-count{
  font-family: monospace; margin-left: auto;
  display: flex; align-items: baseline; gap: 2px;
}
.active-count .big{ font-size: 22px; font-weight: 900; color: var(--green); }
.active-count .small{ font-size: 14px; color: var(--text-secondary); }
.active-count .lbl{ font-size: 11px; letter-spacing: 1px; color: var(--text-secondary); margin-left: 4px; }

/* ══ RELAY ROW ══ */
.relay-row{
  border-radius: 11px;
  border: 1px solid var(--border);
  background: var(--bg1);
  padding: 9px 12px;
  display: flex; align-items: center; gap: 10px;
  margin-bottom: 8px; cursor: pointer;
  transition: background .22s, border-color .22s, box-shadow .22s;
  user-select: none;
}
.relay-row.on{
  background: var(--green-dim); border-color: rgba(0,230,118,.5);
  box-shadow: 0 0 12px rgba(0,230,118,.18);
}
.relay-row.manual-off{
  background: var(--amber-dim); border-color: rgba(255,171,0,.4);
}
.relay-num{
  width: 30px; height: 30px; border-radius: 8px; flex-shrink: 0;
  display: flex; align-items: center; justify-content: center;
  font-size: 13px; font-weight: 900;
  background: rgba(0,230,118,.1); border: 1px solid rgba(0,230,118,.25);
  color: var(--green);
  transition: background .22s, color .22s;
}
.relay-row.manual-off .relay-num{
  background: rgba(255,171,0,.15); border-color: rgba(255,171,0,.35); color: var(--amber);
}
.relay-row:not(.on):not(.manual-off) .relay-num{
  background: rgba(255,255,255,.04); border-color: var(--border); color: var(--text-dim);
}
.relay-label{
  flex: 1; font-size: 13px; font-weight: 700;
  color: var(--text-secondary); white-space: nowrap; overflow: hidden; text-overflow: ellipsis;
}
.relay-row.on .relay-label{ color: var(--text-primary); }
.mode-badge{
  padding: 3px 7px; border-radius: 5px;
  font-size: 9px; font-weight: 800; letter-spacing: .8px;
  background: var(--bg3); border: 1px solid var(--border); color: var(--text-secondary);
  flex-shrink: 0;
}
.mode-badge.manual{
  background: var(--amber-dim); border-color: rgba(255,171,0,.4); color: var(--amber);
}
.auto-btn{
  padding: 3px 7px; border-radius: 5px; border: 1px solid rgba(0,230,118,.35);
  background: var(--green-dim); color: var(--green);
  font-size: 12px; font-weight: 900; cursor: pointer; flex-shrink: 0;
  display: none;
}
.relay-row.manual-off .auto-btn,
.relay-row.on.manual .auto-btn{ display: inline-flex; align-items: center; }

/* Toggle switch */
.toggle-sw{
  width: 52px; height: 28px; border-radius: 14px; flex-shrink: 0;
  background: var(--bg3); border: 1.5px solid var(--border);
  position: relative; pointer-events: none;
  transition: background .22s, border-color .22s, box-shadow .22s;
  display: flex; align-items: center;
}
.relay-row.on .toggle-sw{
  background: var(--green); border-color: var(--green);
  box-shadow: 0 0 8px rgba(0,230,118,.4);
}
.toggle-knob{
  width: 22px; height: 22px; border-radius: 50%;
  background: var(--text-dim); position: absolute; left: 3px;
  transition: left .22s, background .22s;
  display: flex; align-items: center; justify-content: center;
  font-size: 9px; font-weight: 900; letter-spacing: .5px;
  color: var(--text-secondary);
}
.relay-row.on .toggle-knob{
  left: calc(100% - 25px); background: var(--bg0); color: var(--bg0);
}
.toggle-knob::after{ content: attr(data-label); }

/* ══ SCHEDULE TAB ══ */
.schedule-card{
  background: var(--bg1); border: 1px solid var(--border); border-radius: 11px;
  padding: 10px; margin-bottom: 7px;
}
.sch-row1{ display: flex; align-items: center; gap: 7px; flex-wrap: wrap; }
.sch-badge{
  width: 24px; height: 24px; border-radius: 6px; flex-shrink: 0;
  display: flex; align-items: center; justify-content: center;
  background: var(--green-dim); border: 1px solid rgba(0,230,118,.35);
  font-size: 11px; font-weight: 900; color: var(--green);
}
.sch-input{
  flex: 1; min-width: 80px;
  background: var(--bg2); border: 1px solid var(--border); border-radius: 6px;
  color: var(--text-primary); font-size: 12px; font-weight: 700;
  padding: 5px 8px; outline: none; transition: border-color .15s;
}
.sch-input:focus{ border-color: var(--green); }
.gear-btn{
  display: flex; align-items: center; gap: 5px;
  padding: 5px 9px; border-radius: 7px; border: 1px solid var(--border);
  background: var(--bg2); color: var(--text-secondary);
  cursor: pointer; font-size: 11px; font-weight: 800; flex-shrink: 0;
  transition: border-color .15s, color .15s;
}
.gear-btn:hover{ border-color: var(--green); color: var(--green); }
.gear-btn svg{ width: 13px; height: 13px; }
.cycle-count-badge{ font-family: monospace; font-size: 11px; font-weight: 900; }
.cycle-count-badge.has-cycles{ color: var(--green); }
.sch-summary{
  font-size: 11px; font-family: monospace; font-weight: 700;
  color: var(--text-dim); padding: 3px 2px 0;
}
.days-row{ display: flex; align-items: center; gap: 4px; margin-top: 7px; }
.day-chip{
  width: 30px; height: 22px; border-radius: 5px; cursor: pointer;
  display: flex; align-items: center; justify-content: center;
  font-size: 9px; font-weight: 900; color: var(--text-dim);
  background: var(--bg3); border: 1px solid var(--border);
  transition: background .15s, border-color .15s, color .15s;
  user-select: none;
}
.day-chip.active{
  background: var(--green-dim); border-color: rgba(0,230,118,.65); color: var(--green);
}
.day-count{
  margin-left: auto; font-size: 10px; font-weight: 800; font-family: monospace;
  color: var(--text-dim);
}
.day-count.has-days{ color: var(--green); }

/* ══ CYCLES MODAL ══ */
.cycles-overlay{
  position:fixed;inset:0;background:rgba(0,0,0,.65);z-index:9100;
  display:none;align-items:center;justify-content:center;padding:16px;
}
.cycles-overlay.open{display:flex;}
.cycles-card{
  background:var(--bg1);border:1px solid var(--border);border-radius:18px;
  width:min(420px,100%);box-shadow:0 24px 70px rgba(0,0,0,.5);overflow:hidden;
}
.cycles-header{
  display:flex;align-items:center;gap:10px;
  padding:14px 16px;border-bottom:1px solid var(--border);
  background:linear-gradient(180deg,rgba(0,230,118,.08) 0%,transparent 100%);
}
.cycles-header-title{flex:1;font-size:12px;font-weight:900;letter-spacing:.8px;}
.cycles-close-btn{
  width:28px;height:28px;border:1px solid var(--border);border-radius:7px;
  background:var(--bg2);color:var(--text-secondary);
  display:flex;align-items:center;justify-content:center;cursor:pointer;font-size:15px;
}
.cycles-list{padding:8px 12px;min-height:54px;}
.cycle-row{
  display:flex;align-items:center;gap:6px;padding:5px 0;
  border-bottom:1px solid var(--border);
}
.cycle-row:last-child{border-bottom:none;}
.cycle-idx{
  width:22px;font-size:10px;font-weight:800;font-family:monospace;
  color:var(--text-dim);flex-shrink:0;text-align:center;
}
.cycle-time-btn{
  padding:5px 8px;border-radius:6px;border:1px solid var(--border);
  background:var(--bg2);color:var(--text-primary);
  font-size:13px;font-weight:900;font-family:monospace;
  cursor:pointer;display:flex;align-items:center;gap:4px;flex-shrink:0;
}
.cycle-time-btn svg{width:11px;height:11px;color:var(--green);}
.cycle-dur-wrap{
  display:flex;align-items:center;flex:1;min-width:0;
  background:var(--bg2);border:1px solid var(--border);border-radius:6px;
}
.cycle-dur-btn{
  border:none;background:none;cursor:pointer;color:var(--green);
  padding:6px 9px;font-size:16px;line-height:1;flex-shrink:0;
}
.cycle-dur-btn:disabled{color:var(--text-dim);cursor:default;}
.cycle-dur-input{
  flex:1;border:none;background:none;outline:none;
  text-align:center;font-size:14px;font-weight:900;font-family:monospace;
  color:var(--text-primary);width:0;min-width:0;padding:0;
}
.cycle-dur-unit{font-size:9px;font-weight:600;color:var(--text-dim);padding-right:7px;flex-shrink:0;}
.cycle-del-btn{
  width:28px;height:28px;border:1px solid rgba(255,23,68,.3);border-radius:6px;
  background:var(--red-dim);color:var(--red);
  display:flex;align-items:center;justify-content:center;cursor:pointer;flex-shrink:0;
}
.cycle-del-btn svg{width:12px;height:12px;}
.cycles-footer{
  display:flex;align-items:center;gap:8px;
  padding:10px 12px 14px;border-top:1px solid var(--border);
}
.add-cycle-btn{
  flex:1;height:36px;border:1px dashed rgba(0,230,118,.4);border-radius:8px;
  background:rgba(0,230,118,.05);color:var(--green);
  font-size:12px;font-weight:800;letter-spacing:.4px;
  cursor:pointer;display:flex;align-items:center;justify-content:center;gap:6px;
}
.add-cycle-btn:disabled{border-color:var(--border);color:var(--text-dim);cursor:default;background:none;}
.add-cycle-btn svg{width:13px;height:13px;}
.cycles-count-lbl{font-size:11px;font-weight:800;font-family:monospace;color:var(--text-dim);}
.cycles-count-lbl.has-cycles{color:var(--green);}
.cycles-done-btn{
  height:36px;padding:0 18px;border:1px solid var(--border);border-radius:8px;
  background:var(--bg2);color:var(--text-secondary);font-size:12px;font-weight:800;cursor:pointer;
}
.xlsx-export-btn{
  display:flex;align-items:center;gap:7px;
  width:100%;height:38px;border:1px solid rgba(0,176,255,.35);border-radius:9px;
  background:rgba(0,176,255,.07);color:var(--blue);
  font-size:12px;font-weight:800;letter-spacing:.5px;cursor:pointer;
  justify-content:center;margin-bottom:10px;
  transition:background .15s,border-color .15s;
}
.xlsx-export-btn:hover{background:rgba(0,176,255,.14);border-color:rgba(0,176,255,.6);}
.xlsx-export-btn svg{width:15px;height:15px;}

/* ══ OVERLAP WARNING MODAL ══ */
.overlap-overlay{
  position:fixed;inset:0;background:rgba(0,0,0,.65);z-index:9200;
  display:none;align-items:center;justify-content:center;padding:20px;
}
.overlap-overlay.open{display:flex;}
.overlap-card{
  background:var(--bg1);border:1px solid rgba(255,171,0,.4);border-radius:18px;
  width:min(380px,100%);box-shadow:0 24px 70px rgba(0,0,0,.5);padding:22px 20px 18px;
}
.overlap-title{
  display:flex;align-items:center;gap:10px;
  font-size:13px;font-weight:900;color:var(--amber);margin-bottom:12px;
}
.overlap-title svg{width:20px;height:20px;color:var(--amber);flex-shrink:0;}
.overlap-list{margin:0 0 12px;padding:0;list-style:none;}
.overlap-list li{
  padding:6px 10px;border-radius:7px;margin-bottom:4px;
  background:rgba(255,171,0,.07);border:1px solid rgba(255,171,0,.2);
  font-size:12px;color:var(--text-primary);font-family:monospace;font-weight:700;
}
.overlap-note{font-size:11px;color:var(--text-secondary);margin-bottom:14px;}
.overlap-ok-btn{
  width:100%;height:44px;border:none;border-radius:10px;cursor:pointer;
  background:var(--amber);color:var(--bg0);font-size:12px;font-weight:900;letter-spacing:.6px;
}

/* ══ SAVE BAR ══ */
.save-bar{
  background: var(--bg1); border-top: 1px solid var(--border);
  padding: 12px 16px 20px;
  position: sticky; bottom: 0;
}
.save-btn{
  width: 100%; height: 50px; border: none; border-radius: 12px; cursor: pointer;
  background: var(--green); color: var(--bg0);
  font-size: 13px; font-weight: 900; letter-spacing: 1.5px;
  display: flex; align-items: center; justify-content: center; gap: 8px;
  transition: opacity .2s;
}
.save-btn:disabled{ background: var(--green-dim); color: var(--text-dim); cursor: default; }
.save-btn svg{ width: 18px; height: 18px; }

/* ══ MESSAGES ══ */
.msg-box{
  padding: 10px 12px; border-radius: 8px; margin-bottom: 10px;
  display: flex; align-items: center; gap: 8px;
  font-size: 13px;
}
.msg-box svg{ width: 16px; height: 16px; flex-shrink: 0; }
.msg-box.ok{ background: var(--green-dim); border: 1px solid rgba(0,230,118,.4); color: var(--green); }
.msg-box.err{ background: var(--red-dim); border: 1px solid rgba(255,23,68,.4); color: var(--red); }

/* ══ LIVE BADGE ══ */
.live-badge{
  display: inline-flex; align-items: center; gap: 6px;
  padding: 4px 10px; border-radius: 6px;
  font-size: 11px; font-weight: 800; letter-spacing: .8px;
}
.live-badge.live{ background: rgba(0,230,118,.1); border: 1px solid rgba(0,230,118,.4); color: var(--green); }
.live-badge.stale{ background: rgba(255,23,68,.08); border: 1px solid rgba(255,23,68,.35); color: var(--red); }

/* ══ LOGIN MODAL ══ */
.modal-overlay{
  position: fixed; inset: 0; background: rgba(0,0,0,.6); z-index: 9999;
  display: none; align-items: center; justify-content: center; padding: 20px;
}
.modal-overlay.open{ display: flex; }
.modal-card{
  width: min(440px, 100%); background: var(--bg1); border-radius: 20px;
  border: 1px solid var(--border); box-shadow: 0 30px 80px rgba(0,0,0,.5);
  overflow: hidden;
}
.modal-header{
  padding: 20px 22px;
  background: linear-gradient(180deg, rgba(0,230,118,.12) 0%, rgba(0,230,118,.03) 100%);
  border-bottom: 1px solid var(--border);
  display: flex; align-items: center; gap: 14px;
}
.modal-logo{
  width: 48px; height: 48px; border-radius: 14px;
  background: var(--green-dim); border: 1.5px solid rgba(0,230,118,.4);
  box-shadow: 0 0 24px rgba(0,230,118,.2);
  display: flex; align-items: center; justify-content: center; font-size: 22px;
  flex-shrink: 0;
}
.modal-title{ font-size: 20px; font-weight: 900; letter-spacing: 1px; }
.modal-sub{ font-size: 12px; color: var(--text-secondary); margin-top: 2px; }
.modal-body{ padding: 20px 22px; }
.field-label{
  font-size: 11px; font-weight: 800; letter-spacing: 1.4px; color: var(--text-secondary);
  text-transform: uppercase; margin-bottom: 6px; display: flex; align-items: center; gap: 6px;
}
.field-label svg{ width: 12px; height: 12px; }
.modal-input{
  width: 100%; padding: 11px 14px;
  background: var(--bg2); border: 1px solid var(--border); border-radius: 10px;
  color: var(--text-primary); font-size: 14px; outline: none;
  transition: border-color .15s, box-shadow .15s;
  margin-bottom: 14px;
}
.modal-input:focus{
  border-color: var(--green);
  box-shadow: 0 0 0 3px rgba(0,230,118,.12);
}
.modal-footer{ padding: 16px 22px; border-top: 1px solid var(--border); }
.login-btn{
  width: 100%; height: 52px; border: none; border-radius: 12px; cursor: pointer;
  background: var(--green); color: var(--bg0);
  font-size: 14px; font-weight: 900; letter-spacing: 2px;
  display: flex; align-items: center; justify-content: center;
}
.login-btn:disabled{ background: var(--green-dim); color: var(--text-dim); cursor: default; }

/* ══ ADMIN SECTION ══ */
.admin-field-group{ margin-bottom: 14px; }
.admin-field-group label{
  display: block; margin-bottom: 6px;
  font-size: 11px; font-weight: 700; letter-spacing: 1.2px;
  color: var(--text-secondary); text-transform: uppercase;
}
.admin-input{
  width: 100%; padding: 10px 12px;
  background: var(--bg2); border: 1px solid var(--border); border-radius: 10px;
  color: var(--text-primary); font-size: 13px; outline: none;
  transition: border-color .15s;
}
.admin-input:focus{ border-color: var(--green); }
.admin-btn{
  padding: 10px 18px; border-radius: 10px; border: 1px solid var(--border);
  background: var(--bg2); color: var(--text-primary); font-size: 12px; font-weight: 700;
  cursor: pointer; letter-spacing: .5px;
  display: inline-flex; align-items: center; gap: 6px;
  transition: background .15s, border-color .15s;
}
.admin-btn:hover{ background: var(--bg3); border-color: var(--border-bright); }
.admin-btn.primary{
  background: var(--green-dim); border-color: rgba(0,230,118,.4); color: var(--green);
}
.admin-btn.danger{
  background: var(--red-dim); border-color: rgba(255,23,68,.4); color: var(--red);
}
.ota-file-area{width:100%;padding:18px 14px;background:var(--bg2);border:1.5px dashed var(--border-bright);border-radius:10px;color:var(--text-secondary);font-size:12px;cursor:pointer;text-align:center;transition:border-color .15s,background .15s;}
.ota-file-area:hover{border-color:rgba(0,230,118,.4);background:var(--green-dim);}
hr.divider{
  border: none; border-top: 1px solid var(--border);
  margin: 20px 0;
}
.static-toggle-row{
  display: flex; align-items: center; gap: 10px; margin-bottom: 14px; cursor: pointer;
}
.static-toggle-row input[type=checkbox]{
  width: 18px; height: 18px; accent-color: var(--green); cursor: pointer;
}
.static-toggle-row span{ font-size: 13px; font-weight: 700; color: var(--text-primary); }

/* ══ WIFI NETWORK LIST ══ */
.wifi-list{
  border: 1px solid var(--border); border-radius: 10px;
  background: var(--bg2); overflow: hidden; margin-top: 10px;
  max-height: 220px; overflow-y: auto;
}
.wifi-item{
  display: flex; align-items: center; gap: 10px; padding: 9px 12px;
  cursor: pointer; border-bottom: 1px solid var(--border);
  transition: background .15s;
}
.wifi-item:last-child{ border-bottom: none; }
.wifi-item:hover{ background: rgba(0,230,118,.06); }
.wifi-item.selected{ background: rgba(0,230,118,.1); }
.wifi-item-name{ flex: 1; font-size: 13px; color: var(--text-primary); }
.wifi-item-rssi{ font-size: 11px; color: var(--text-secondary); font-family: monospace; }
.wifi-bars{ display: flex; align-items: flex-end; gap: 2px; height: 13px; }
.wifi-bars span{
  display: block; width: 3px; border-radius: 2px; background: var(--bg3);
}
.wifi-bars span:nth-child(1){ height: 4px; }
.wifi-bars span:nth-child(2){ height: 7px; }
.wifi-bars span:nth-child(3){ height: 10px; }
.wifi-bars span:nth-child(4){ height: 13px; }
.wifi-bars.l1 span:nth-child(-n+1),
.wifi-bars.l2 span:nth-child(-n+2),
.wifi-bars.l3 span:nth-child(-n+3),
.wifi-bars.l4 span:nth-child(-n+4){ background: var(--green); }

/* Soil bar */
.soil-bar-wrap{
  height: 8px; background: var(--bg3); border-radius: 4px; overflow: hidden; margin-top: 6px;
}
.soil-bar-fill{
  height: 100%; border-radius: 4px; width: 0%;
  transition: width .6s ease;
  box-shadow: 0 0 6px currentColor;
}

/* ══ SCROLLBAR ══ */
::-webkit-scrollbar{ width: 6px; }
::-webkit-scrollbar-track{ background: var(--bg0); }
::-webkit-scrollbar-thumb{ background: var(--border); border-radius: 3px; }

/* ══ LOADING SPINNER ══ */
@keyframes spin{ to{ transform: rotate(360deg); } }
.spinner{
  width: 20px; height: 20px; border: 2.5px solid var(--bg3);
  border-top-color: var(--green); border-radius: 50%;
  animation: spin 1s linear infinite;
}

/* ══ MANUAL TIMER MODAL ══ */
.mt-overlay{
  position:fixed;inset:0;background:rgba(0,0,0,.65);z-index:9000;
  display:none;align-items:center;justify-content:center;padding:20px;
}
.mt-overlay.open{display:flex;}
.mt-card{
  background:var(--bg1);border:1px solid var(--border);border-radius:18px;
  padding:22px 24px 18px;width:min(320px,100%);box-shadow:0 20px 60px rgba(0,0,0,.5);
}
.mt-title{font-size:12px;font-weight:800;letter-spacing:1.8px;color:var(--text-secondary);text-transform:uppercase;margin-bottom:6px;}
.mt-relay-name{font-size:16px;font-weight:900;color:var(--text-primary);margin-bottom:14px;}
.mt-dur-row{display:flex;align-items:center;gap:10px;justify-content:center;margin-bottom:16px;}
.mt-dur-btn{
  width:40px;height:40px;border-radius:10px;border:1px solid var(--border);
  background:var(--bg2);color:var(--green);font-size:20px;cursor:pointer;
  display:flex;align-items:center;justify-content:center;
}
.mt-dur-val{
  min-width:80px;text-align:center;
  font-size:28px;font-weight:900;font-family:monospace;color:var(--text-primary);
}
.mt-dur-unit{font-size:12px;color:var(--text-secondary);}
.mt-actions{display:flex;gap:10px;}
.mt-btn{flex:1;height:44px;border:none;border-radius:10px;cursor:pointer;font-size:13px;font-weight:900;letter-spacing:.8px;}
.mt-btn.cancel{background:var(--bg3);color:var(--text-secondary);}
.mt-btn.ok{background:var(--green);color:var(--bg0);}
.mt-btn.no-timer{background:var(--bg3);color:var(--amber);border:1px solid rgba(255,171,0,.3);flex:none;padding:0 14px;}
.timer-badge{
  font-size:10px;font-family:monospace;font-weight:800;
  padding:2px 6px;border-radius:4px;
  background:rgba(0,176,255,.12);border:1px solid rgba(0,176,255,.3);color:var(--blue);
  margin-left:4px;
}

/* ══ ALL-OFF BUTTON ══ */
.all-off-btn{
  padding:8px 14px;border-radius:8px;border:1px solid rgba(255,23,68,.35);
  background:var(--red-dim);color:var(--red);font-size:11px;font-weight:800;letter-spacing:.8px;
  cursor:pointer;display:inline-flex;align-items:center;gap:6px;
  transition:background .15s,border-color .15s;
}
.all-off-btn:hover{background:rgba(255,23,68,.18);border-color:rgba(255,23,68,.6);}

/* ══ TIME PICKER MODAL ══ */
.tp-overlay{
  position:fixed;inset:0;background:rgba(0,0,0,.65);z-index:9150;
  display:none;align-items:center;justify-content:center;padding:20px;
}
.tp-overlay.open{display:flex;}
.tp-card{
  background:var(--bg1);border:1px solid var(--border);border-radius:18px;
  padding:22px 24px 18px;width:min(320px,100%);box-shadow:0 20px 60px rgba(0,0,0,.5);
}
.tp-title{font-size:12px;font-weight:800;letter-spacing:1.8px;color:var(--text-secondary);text-transform:uppercase;margin-bottom:14px;}
.tp-input{
  width:100%;padding:12px 14px;border-radius:10px;
  background:var(--bg2);border:1px solid var(--border);
  color:var(--text-primary);font-size:22px;font-family:monospace;font-weight:900;
  outline:none;text-align:center;
  transition:border-color .15s,box-shadow .15s;
}
.tp-input:focus{border-color:var(--green);box-shadow:0 0 0 3px rgba(0,230,118,.12);}
.tp-actions{display:flex;gap:10px;margin-top:16px;}
.tp-btn{flex:1;height:44px;border:none;border-radius:10px;cursor:pointer;font-size:13px;font-weight:900;letter-spacing:.8px;}
.tp-btn.cancel{background:var(--bg3);color:var(--text-secondary);}
.tp-btn.ok{background:var(--green);color:var(--bg0);}

/* ══ MISC ══ */
.info-note{
  font-size: 11px; color: var(--text-dim); line-height: 1.5; margin-top: 8px;
}

/* ══ ADMIN TAB SCROLL AREA ══ */
#tab-admin{ overflow-y: auto; max-height: calc(100vh - 170px); }

/* ══ LOG TAB ══ */
#tab-log{ overflow-y: auto; max-height: calc(100vh - 170px); }
.log-entry{
  display: flex; align-items: center; gap: 10px;
  padding: 7px 12px; border-bottom: 1px solid var(--border);
  font-size: 12px; font-family: monospace;
}
.log-entry:last-child{ border-bottom: none; }
.log-entry.on .log-state{ color: var(--green); }
.log-entry.off .log-state{ color: var(--red); }
.log-ts{ color: var(--text-dim); flex-shrink: 0; min-width: 140px; }
.log-relay{ color: var(--text-secondary); flex-shrink: 0; min-width: 60px; }
.log-state{ font-weight: 900; letter-spacing: .5px; flex-shrink: 0; min-width: 32px; }
.log-src{
  padding: 2px 6px; border-radius: 4px; font-size: 9px; font-weight: 800; letter-spacing: .6px;
  flex-shrink: 0;
}
.log-src.manual{ background: var(--amber-dim); color: var(--amber); }
.log-src.auto{ background: var(--blue-dim); color: var(--blue); }
.log-src.schedule{ background: var(--green-dim); color: var(--green); }
.log-empty{
  padding: 32px; text-align: center;
  font-size: 13px; color: var(--text-dim);
}
.log-filter-bar{
  display: flex; flex-wrap: wrap; gap: 6px; margin-bottom: 10px;
}
.log-chip{
  padding: 3px 10px; border-radius: 12px; font-size: 11px; font-weight: 700;
  letter-spacing: .4px; cursor: pointer; border: 1px solid var(--border);
  background: var(--bg2); color: var(--text-secondary);
  transition: background .15s, color .15s, border-color .15s;
  user-select: none;
}
.log-chip.active{
  background: var(--green-dim); color: var(--green); border-color: var(--green);
}
.log-chip.sys.active{
  background: rgba(0,188,212,.15); color: #00bcd4; border-color: rgba(0,188,212,.4);
}

/* ══ TOAST NOTIFICATIONS ══ */
#toastContainer{
  position:fixed;bottom:20px;right:16px;z-index:99999;
  display:flex;flex-direction:column;gap:8px;pointer-events:none;
  max-width:320px;
}
.toast{
  display:flex;align-items:center;gap:10px;padding:10px 14px;border-radius:10px;
  font-size:13px;font-weight:700;box-shadow:0 8px 28px rgba(0,0,0,.5);
  pointer-events:auto;animation:toastIn .22s ease;word-break:break-word;
}
.toast.ok{background:var(--green-dim);border:1px solid rgba(0,230,118,.55);color:var(--green);}
.toast.err{background:var(--red-dim);border:1px solid rgba(255,23,68,.55);color:var(--red);}
.toast.warn{background:var(--amber-dim);border:1px solid rgba(255,171,0,.55);color:var(--amber);}
.toast.info{background:var(--blue-dim);border:1px solid rgba(0,176,255,.55);color:var(--blue);}
.toast.out{animation:toastOut .28s ease forwards;}
@keyframes toastIn{from{opacity:0;transform:translateX(28px)}to{opacity:1;transform:none}}
@keyframes toastOut{to{opacity:0;transform:translateX(28px)}}

/* ══ NEXT IRRIGATION PANEL ══ */
.next-irr-row{display:flex;align-items:center;gap:16px;flex-wrap:wrap;margin-bottom:6px;}
.next-irr-time{font-size:26px;font-weight:900;font-family:monospace;color:var(--green);line-height:1;}
.next-irr-zone{font-size:13px;font-weight:900;color:var(--text-primary);}
.next-irr-cd{font-size:11px;color:var(--text-secondary);font-family:monospace;margin-top:2px;}
.today-total{font-size:11px;color:var(--text-secondary);padding-top:4px;border-top:1px solid var(--border);margin-top:4px;}

/* ══ CONFLICT BADGE (PROGRAM tab) ══ */
.conflict-tag{
  display:inline-flex;align-items:center;gap:3px;
  padding:2px 6px;border-radius:5px;font-size:10px;font-weight:800;letter-spacing:.5px;
  background:rgba(255,171,0,.12);border:1px solid rgba(255,171,0,.4);color:var(--amber);
  flex-shrink:0;
}

/* ══ TIMER PRESETS ══ */
.timer-presets{display:flex;gap:6px;margin-bottom:14px;}
.timer-preset-btn{
  flex:1;height:34px;border-radius:8px;
  border:1px solid var(--border);background:var(--bg2);color:var(--text-secondary);
  font-size:11px;font-weight:800;cursor:pointer;
  transition:background .15s,border-color .15s,color .15s;
}
.timer-preset-btn.sel{
  background:var(--green-dim);border-color:rgba(0,230,118,.5);color:var(--green);
}

/* ══ COPY ZONE BUTTON ══ */
.copy-zone-btn{
  padding:4px 8px;border-radius:6px;border:1px solid var(--border);
  background:var(--bg2);color:var(--text-secondary);font-size:11px;font-weight:700;
  cursor:pointer;display:flex;align-items:center;gap:4px;flex-shrink:0;
  transition:border-color .15s,color .15s;position:relative;
}
.copy-zone-btn:hover{border-color:var(--blue);color:var(--blue);}
.copy-zone-popup{
  position:absolute;top:calc(100% + 4px);right:0;z-index:200;
  background:var(--bg1);border:1px solid var(--border);border-radius:9px;
  padding:4px;min-width:130px;box-shadow:0 8px 24px rgba(0,0,0,.4);display:none;
}
.copy-zone-popup.open{display:block;}
.copy-zone-item{
  padding:6px 10px;border-radius:6px;font-size:12px;font-weight:700;cursor:pointer;
  color:var(--text-primary);transition:background .12s;white-space:nowrap;
}
.copy-zone-item:hover{background:var(--bg3);}

/* ══ NEXT-RUN BADGE (Control tab) ══ */
.next-run-badge{
  font-size:10px;font-family:monospace;font-weight:800;
  padding:2px 6px;border-radius:4px;
  background:rgba(0,176,255,.1);border:1px solid rgba(0,176,255,.28);color:var(--blue);
  margin-left:4px;
}

/* ══ DAY CHIP — touch-friendly ══ */
.day-chip{width:34px;height:34px;font-size:10px;}
</style>
<script src="https://cdn.jsdelivr.net/npm/pako@2.1.0/dist/pako.min.js"></script>
</head>
<body>

<!-- APP BAR -->
<div class="appbar">
  <div class="appbar-logo">💧</div>
  <div class="appbar-title">IRIGARE WEMOS</div>
  <div class="appbar-actions">
    <span id="rtcDate" style="font-weight:700;font-size:13px;letter-spacing:.5px;margin-right:10px">-</span>
    <span id="updateTime" style="font-weight:700;font-size:13px;letter-spacing:.5px;padding:4px 8px">--:--:--</span>
    <button class="icon-btn" id="btnOTA" title="Actualizare firmware OTA">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><polyline points="16 16 12 12 8 16"/><line x1="12" y1="12" x2="12" y2="21"/><path d="M20.39 18.39A5 5 0 0018 9h-1.26A8 8 0 103 16.3"/></svg>
    </button>
    <button class="icon-btn" id="btnOpenChangePass" title="Schimbă parola">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
    </button>
    <button class="icon-btn" id="btnLogout" title="Deconectare">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M9 21H5a2 2 0 01-2-2V5a2 2 0 012-2h4"/><polyline points="16 17 21 12 16 7"/><line x1="21" y1="12" x2="9" y2="12"/></svg>
    </button>
  </div>
</div>

<!-- TAB BAR -->
<div class="tabbar">
  <button class="tab-btn active" data-tab="status">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><polyline points="22 12 18 12 15 21 9 3 6 12 2 12"/></svg>
    STATUS
  </button>
  <button class="tab-btn" data-tab="control">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="3"/><path d="M19.07 4.93l-1.41 1.41M5.34 18.66l-1.41 1.41M20 12h-2M6 12H4M18.66 18.66l-1.41-1.41M6.75 6.75L5.34 5.34"/><circle cx="12" cy="12" r="9"/></svg>
    CONTROL
  </button>
  <button class="tab-btn" data-tab="schedule">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>
    PROGRAM
  </button>
  <button class="tab-btn" data-tab="admin">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="3"/><path d="M19.07 4.93l-1.41 1.41M5.34 18.66l-1.41 1.41M20 12h-2M6 12H4M18.66 18.66l-1.41-1.41M6.75 6.75L5.34 5.34"/></svg>
    ADMIN
  </button>
  <button class="tab-btn" data-tab="log">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M14 2H6a2 2 0 00-2 2v16a2 2 0 002 2h12a2 2 0 002-2V8z"/><polyline points="14 2 14 8 20 8"/><line x1="16" y1="13" x2="8" y2="13"/><line x1="16" y1="17" x2="8" y2="17"/><polyline points="10 9 9 9 8 9"/></svg>
    JURNAL
  </button>
</div>

<!-- MAIN -->
<div class="main">

<!-- ══ STATUS TAB ══ -->
<div id="tab-status" class="tab-content active">

  <!-- Live + Mode badges -->
  <div style="display:flex;gap:8px;margin-bottom:12px;flex-wrap:wrap">
    <span id="liveBadge" class="live-badge stale">
      <span class="dot" style="background:var(--red)"></span>OPRIT
    </span>
    <span id="modeBadge" class="status-pill" style="background:rgba(0,230,118,.1);border:1px solid rgba(0,230,118,.4);color:var(--green)">
      <span class="dot" style="background:var(--green)"></span>AUTO
    </span>
  </div>

  <!-- Network + WiFi row -->
  <div class="row2">
    <div id="rtcTime" style="display:none"></div>
    <div class="panel">
      <div class="section-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="2" y="2" width="20" height="8" rx="2"/><rect x="2" y="14" width="20" height="8" rx="2"/><line x1="6" y1="6" x2="6" y2="6"/><line x1="6" y1="18" x2="6" y2="18"/></svg>
        REȚEA
      </div>
      <div class="mono-val" id="ipAddr" style="font-size:14px">-</div>
      <div style="margin-top:4px;display:flex;align-items:center;gap:6px;flex-wrap:wrap">
        <span id="inetBadge" class="status-pill" style="font-size:10px;padding:3px 8px;background:rgba(61,80,64,.5);border:1px solid var(--border);color:var(--text-dim)">
          <span class="dot" style="background:var(--text-dim)"></span>–
        </span>
        <span id="ipTypeBadge" class="status-pill" style="font-size:10px;padding:3px 8px;background:rgba(61,80,64,.5);border:1px solid var(--border);color:var(--text-dim)">
          <span class="dot" style="background:var(--text-dim)"></span>–
        </span>
      </div>
    </div>
    <div class="panel">
      <div class="section-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M5 12.55a11 11 0 0114.08 0M1.42 9a16 16 0 0121.16 0M8.53 16.11a6 6 0 016.95 0M12 20h.01"/></svg>
        SEMNAL WIFI
      </div>
      <div style="display:flex;align-items:center;gap:16px">
        <div id="wifiMeter" class="wifi-meter">
          <div class="wifi-bar" style="height:10px"></div>
          <div class="wifi-bar" style="height:16px"></div>
          <div class="wifi-bar" style="height:22px"></div>
          <div class="wifi-bar" style="height:28px"></div>
        </div>
        <div>
          <div class="mono-val lg"><span id="rssiVal">-</span><span style="font-size:14px;color:var(--text-secondary)"> dBm</span></div>
          <div id="rssiLabel" style="font-size:12px;color:var(--text-secondary);margin-top:1px">–</div>
        </div>
        <div id="ssidLabel" style="font-size:22px;font-weight:900;color:var(--text-primary);margin-left:4px"></div>
      </div>
    </div>
  </div>

  <!-- BME280 -->
  <div class="panel" style="margin-top:12px">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M14 14.76V3.5a2.5 2.5 0 00-5 0v11.26a4.5 4.5 0 105 0z"/></svg>
      MEDIU AMBIANT
    </div>
    <div class="metrics-row">
      <div class="metric-tile">
        <div class="metric-icon">🌡️</div>
        <div class="metric-val" id="tempVal" style="color:var(--green)">-</div>
        <div class="metric-unit">°C</div>
        <div class="metric-lbl">TEMP</div>
      </div>
      <div class="metric-tile">
        <div class="metric-icon">💧</div>
        <div class="metric-val" id="humVal" style="color:var(--blue)">-</div>
        <div class="metric-unit">%</div>
        <div class="metric-lbl">UMID</div>
      </div>
      <div class="metric-tile">
        <div class="metric-icon">🔄</div>
        <div class="metric-val" id="presVal" style="color:var(--amber)">-</div>
        <div class="metric-unit">hPa</div>
        <div class="metric-lbl">PRES</div>
      </div>
    </div>
  </div>

  <!-- Soil moisture -->
  <div class="panel" style="margin-top:12px">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M12 22a7 7 0 007-7c0-2-1-3.9-3-5.5s-3.5-4-4-6.5c-.5 2.5-2 4.9-4 6.5C6 11.1 5 13 5 15a7 7 0 007 7z"/></svg>
      UMIDITATE SOL
    </div>
    <div style="display:flex;align-items:baseline;gap:6px">
      <span class="mono-val lg" id="soilPct" style="color:var(--green)">-</span>
      <span style="font-size:14px;color:var(--text-secondary)">%</span>
      <span style="font-size:11px;font-family:monospace;color:var(--text-dim);margin-left:6px" id="soilRaw"></span>
    </div>
    <div class="soil-bar-wrap" style="margin-top:10px">
      <div id="soilBar" class="soil-bar-fill" style="background:var(--green);color:var(--green)"></div>
    </div>
    <div id="soilLabel" style="font-size:11px;color:var(--text-secondary);margin-top:4px">–</div>
  </div>

  <!-- Relay dots overview -->
  <div class="panel" style="margin-top:12px">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="1" y="5" width="22" height="14" rx="2"/><circle cx="8" cy="12" r="2"/><circle cx="16" cy="12" r="2"/><line x1="12" y1="9" x2="12" y2="15"/></svg>
      STARE RELEE
    </div>
    <div id="relayDots" class="relay-dots"></div>
    <div style="display:flex;align-items:center;gap:12px;margin-top:8px;flex-wrap:wrap">
      <div style="display:flex;align-items:center;gap:6px">
        <div class="dot" style="background:var(--green);box-shadow:0 0 6px rgba(0,230,118,.6)"></div>
        <span style="font-size:11px;color:var(--text-secondary)">ON</span>
      </div>
      <div style="display:flex;align-items:center;gap:6px">
        <div class="dot" style="background:var(--amber)"></div>
        <span style="font-size:11px;color:var(--text-secondary)">Manual</span>
      </div>
    </div>
  </div>

  <!-- Următoarea irigare -->
  <div class="panel" id="nextIrrPanel" style="margin-top:12px;display:none">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>
      URMĂTOAREA IRIGARE
    </div>
    <div id="nextIrrContent"></div>
  </div>

</div><!-- /tab-status -->

<!-- ══ CONTROL TAB ══ -->
<div id="tab-control" class="tab-content">
  <div class="panel summary-bar">
    <span id="controlModeBadge" class="status-pill" style="background:rgba(0,230,118,.1);border:1px solid rgba(0,230,118,.4);color:var(--green)">
      <span class="dot" style="background:var(--green)"></span>MOD AUTO
    </span>
    <button class="all-off-btn" id="btnAllOff" title="Oprește toate releele și revine la AUTO">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:13px;height:13px"><line x1="18" y1="6" x2="6" y2="18"/><line x1="6" y1="6" x2="18" y2="18"/></svg>
      OPRIRE TOTALĂ
    </button>
    <div class="active-count">
      <span class="big" id="activeCount">0</span>
      <span class="small" id="totalCount">/8</span>
      <span class="lbl">ACTIVE</span>
    </div>
  </div>
  <div style="margin-top:12px" id="relayRows"></div>
</div>

<!-- ══ SCHEDULE TAB ══ -->
<div id="tab-schedule" class="tab-content" style="padding:16px 16px 0">
  <div style="display:flex;gap:8px;flex-wrap:wrap;margin-bottom:12px">
    <button class="xlsx-export-btn" id="btnExportXlsx">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M14 2H6a2 2 0 00-2 2v16a2 2 0 002 2h12a2 2 0 002-2V8z"/><polyline points="14 2 14 8 20 8"/><polyline points="8 13 12 17 16 13"/><line x1="12" y1="17" x2="12" y2="10"/></svg>
      DESCARCĂ SITUAȚIE CICLURI (.xlsx)
    </button>
    <button class="xlsx-export-btn" id="btnImportCsv">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M14 2H6a2 2 0 00-2 2v16a2 2 0 002 2h12a2 2 0 002-2V8z"/><polyline points="14 2 14 8 20 8"/><polyline points="8 10 12 6 16 10"/><line x1="12" y1="6" x2="12" y2="17"/></svg>
      IMPORT Programe din .CSV
    </button>
    <button class="xlsx-export-btn" id="btnTemplateCsv">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M11 4H4a2 2 0 00-2 2v14a2 2 0 002 2h14a2 2 0 002-2v-7"/><path d="M18.5 2.5a2.121 2.121 0 013 3L12 15l-4 1 1-4 9.5-9.5z"/></svg>
      Export Programe in .CSV
    </button>
  </div>
  <input type="file" id="csvImportInput" accept=".csv" style="display:none"/>
  <div id="scheduleCards"></div>
</div>
<div class="save-bar" id="savebar" style="display:none">
  <div id="schedMsg"></div>
  <button class="save-btn" id="btnSave">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M19 21H5a2 2 0 01-2-2V5a2 2 0 012-2h11l5 5v11a2 2 0 01-2 2z"/><polyline points="17 21 17 13 7 13 7 21"/><polyline points="7 3 7 8 15 8"/></svg>
    SALVEAZĂ PROGRAMĂRILE
  </button>
</div>

<!-- ══ ADMIN TAB ══ -->
<div id="tab-admin" class="tab-content">

  <div class="panel">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M5 12.55a11 11 0 0114.08 0M1.42 9a16 16 0 0121.16 0M8.53 16.11a6 6 0 016.95 0M12 20h.01"/></svg>
      SCHIMBĂ REȚEAUA WIFI
    </div>
    <p class="info-note" style="margin-bottom:12px">Credențialele sunt stocate în NVS. Dispozitivul repornește automat după conectare.</p>

    <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap">
      <button id="btnWifiScan" class="admin-btn">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><circle cx="11" cy="11" r="8"/><line x1="21" y1="21" x2="16.65" y2="16.65"/></svg>
        Scanează rețele
      </button>
      <span id="wifiScanMsg" style="font-size:12px;color:var(--text-secondary)"></span>
    </div>

    <div id="wifiNetList" style="display:none" class="wifi-list"></div>

    <div id="wifiConnectForm" style="display:none;margin-top:12px">
      <div style="font-size:12px;margin-bottom:6px;color:var(--text-secondary)">
        Rețea selectată: <strong id="wifiSelectedName" style="color:var(--text-primary)"></strong>
      </div>
      <input id="wifiPass" type="password" class="admin-input" placeholder="Parolă WiFi (gol pentru rețele deschise)" autocomplete="off"/>

      <!-- IP static opțional la schimbarea rețelei -->
      <label class="static-toggle-row" style="margin-top:10px">
        <input type="checkbox" id="wifiStaticEnabled">
        <span>Configurează IP static pentru această rețea</span>
      </label>
      <div id="wifiStaticFields" style="display:none;margin-top:8px;padding:10px 12px;border-radius:10px;background:var(--bg2);border:1px solid var(--border)">
        <div style="font-size:10px;color:var(--text-secondary);letter-spacing:.8px;margin-bottom:8px">ADRESARE IP NOUĂ</div>
        <div class="admin-field-group">
          <label>ADRESĂ IP</label>
          <input id="wifiNetIp" type="text" class="admin-input" placeholder="ex: 192.168.1.200" autocomplete="off"/>
        </div>
        <div class="admin-field-group">
          <label>GATEWAY (ROUTER)</label>
          <input id="wifiNetGw" type="text" class="admin-input" placeholder="ex: 192.168.1.1" autocomplete="off"/>
        </div>
        <div class="admin-field-group">
          <label>MASCĂ DE REȚEA</label>
          <input id="wifiNetSn" type="text" class="admin-input" placeholder="255.255.255.0" autocomplete="off"/>
        </div>
        <div style="display:grid;grid-template-columns:1fr 1fr;gap:12px">
          <div class="admin-field-group">
            <label>DNS 1</label>
            <input id="wifiNetDns1" type="text" class="admin-input" placeholder="8.8.8.8" autocomplete="off"/>
          </div>
          <div class="admin-field-group">
            <label>DNS 2</label>
            <input id="wifiNetDns2" type="text" class="admin-input" placeholder="8.8.4.4" autocomplete="off"/>
          </div>
        </div>
      </div>

      <div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin-top:8px">
        <button id="btnWifiConnect" class="admin-btn primary">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><path d="M5 12.55a11 11 0 0114.08 0"/><path d="M1.42 9a16 16 0 0121.16 0"/><path d="M8.53 16.11a6 6 0 016.95 0"/><line x1="12" y1="20" x2="12.01" y2="20"/></svg>
          Conectează și repornește
        </button>
        <button id="btnWifiCancel" class="admin-btn" style="opacity:.7">Anulează</button>
        <span id="wifiConnectMsg" style="font-size:12px;color:var(--text-secondary)"></span>
      </div>
    </div>
  </div>

  <hr class="divider" style="margin:12px 0"/>

  <div class="panel">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="3" width="18" height="18" rx="2"/><path d="M9 9h.01M15 9h.01M9 15h.01M15 15h.01"/></svg>
      CONFIGURARE IP STATIC
    </div>
    <p class="info-note" style="margin-bottom:12px">Efectiv după repornire. Dezactivat = DHCP.</p>

    <label class="static-toggle-row">
      <input type="checkbox" id="netStaticEnabled">
      <span>Activează IP static</span>
    </label>

    <div id="netStaticFields" style="display:none">
      <div class="admin-field-group">
        <label>ADRESĂ IP</label>
        <input id="netIp" type="text" class="admin-input" placeholder="ex: 192.168.1.200" autocomplete="off"/>
        <div id="netDhcpHint" class="info-note" style="display:none;margin-top:4px"></div>
      </div>
      <div class="admin-field-group">
        <label>GATEWAY (ROUTER)</label>
        <input id="netGw" type="text" class="admin-input" placeholder="ex: 192.168.1.1" autocomplete="off"/>
      </div>
      <div class="admin-field-group">
        <label>MASCĂ DE REȚEA</label>
        <input id="netSn" type="text" class="admin-input" placeholder="255.255.255.0" autocomplete="off"/>
      </div>
      <div style="display:grid;grid-template-columns:1fr 1fr;gap:12px">
        <div class="admin-field-group">
          <label>DNS 1</label>
          <input id="netDns1" type="text" class="admin-input" placeholder="8.8.8.8" autocomplete="off"/>
        </div>
        <div class="admin-field-group">
          <label>DNS 2</label>
          <input id="netDns2" type="text" class="admin-input" placeholder="8.8.4.4" autocomplete="off"/>
        </div>
      </div>
    </div>

    <div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin-top:4px">
      <button id="btnSaveNet" class="admin-btn primary">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><path d="M19 21H5a2 2 0 01-2-2V5a2 2 0 012-2h11l5 5v11a2 2 0 01-2 2z"/><polyline points="17 21 17 13 7 13 7 21"/></svg>
        Salvează
      </button>
      <button id="btnRebootNet" class="admin-btn">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><polyline points="1 4 1 10 7 10"/><path d="M3.51 15a9 9 0 102.13-9.36L1 10"/></svg>
        Repornește
      </button>
      <span id="netMsg" style="font-size:12px;color:var(--text-secondary)"></span>
    </div>
    <div class="info-note" style="margin-top:8px">
      IP curent activ: <strong id="netCurrentIp" style="color:var(--text-primary)">-</strong>
    </div>
  </div>

</div><!-- /tab-admin -->

<!-- ══ LOG TAB ══ -->
<div id="tab-log" class="tab-content">
  <div class="panel">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><path d="M14 2H6a2 2 0 00-2 2v16a2 2 0 002 2h12a2 2 0 002-2V8z"/><polyline points="14 2 14 8 20 8"/><line x1="16" y1="13" x2="8" y2="13"/><line x1="16" y1="17" x2="8" y2="17"/></svg>
      JURNAL MODIFICĂRI RELEE
      <span id="logCount" style="margin-left:auto;font-size:10px;font-family:monospace;color:var(--text-dim)"></span>
    </div>
    <div style="display:flex;gap:8px;margin-bottom:10px">
      <button class="admin-btn" id="btnLogRefresh">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:13px;height:13px"><path d="M23 4v6h-6M1 20v-6h6"/><path d="M3.51 9a9 9 0 0114.85-3.36L23 10M1 14l4.64 4.36A9 9 0 0020.49 15"/></svg>
        Reîncarcă
      </button>
      <button class="admin-btn danger" id="btnLogClear">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:13px;height:13px"><polyline points="3 6 5 6 21 6"/><path d="M19 6l-1 14a2 2 0 01-2 2H8a2 2 0 01-2-2L5 6"/><path d="M10 11v6M14 11v6"/><path d="M9 6V4a1 1 0 011-1h4a1 1 0 011 1v2"/></svg>
        Șterge jurnal
      </button>
      <span id="logMsg" style="font-size:12px;color:var(--text-secondary);align-self:center"></span>
    </div>
    <div id="logFilterBar" class="log-filter-bar" style="display:none"></div>
    <div id="logList" style="background:var(--bg2);border:1px solid var(--border);border-radius:10px;min-height:60px;max-height:calc(100vh - 340px);overflow-y:auto">
      <div class="log-empty">Nicio înregistrare</div>
    </div>
  </div>
</div><!-- /tab-log -->

</div><!-- /main -->

<!-- ══ MANUAL TIMER MODAL ══ -->
<div id="mtModal" class="mt-overlay">
  <div class="mt-card">
    <div class="mt-title">Pornire manuală</div>
    <div id="mtRelayName" class="mt-relay-name"></div>
    <div class="timer-presets">
      <button class="timer-preset-btn" data-min="5">5 min</button>
      <button class="timer-preset-btn" data-min="10">10 min</button>
      <button class="timer-preset-btn sel" data-min="15">15 min</button>
      <button class="timer-preset-btn" data-min="30">30 min</button>
      <button class="timer-preset-btn" data-min="0">✏ Alt</button>
    </div>
    <div class="mt-dur-row" id="mtDurRow" style="display:none">
      <button class="mt-dur-btn" id="mtMinus">−</button>
      <div>
        <div class="mt-dur-val" id="mtDurVal">15</div>
        <div class="mt-dur-unit" style="text-align:center">minute</div>
      </div>
      <button class="mt-dur-btn" id="mtPlus">+</button>
    </div>
    <div class="mt-actions">
      <button class="mt-btn cancel" id="mtCancel">Anulează</button>
      <button class="mt-btn no-timer" id="mtNoTimer">Fără timer</button>
      <button class="mt-btn ok" id="mtOk">Pornește</button>
    </div>
  </div>
</div>

<!-- ══ TIME PICKER MODAL ══ -->
<div id="tpModal" class="tp-overlay">
  <div class="tp-card">
    <div class="tp-title">Ora de pornire</div>
    <input id="tpInput" class="tp-input" type="time" step="60"/>
    <div class="tp-actions">
      <button class="tp-btn cancel" id="tpCancel">Anulează</button>
      <button class="tp-btn ok" id="tpOk">Confirmă</button>
    </div>
  </div>
</div>

<!-- ══ CYCLES MODAL ══ -->
<div id="cyclesModal" class="cycles-overlay">
  <div class="cycles-card">
    <div class="cycles-header">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:15px;height:15px;color:var(--green);flex-shrink:0"><circle cx="12" cy="12" r="3"/><path d="M19.07 4.93l-1.41 1.41M5.34 18.66l-1.41 1.41M20 12h-2M6 12H4M18.66 18.66l-1.41-1.41M6.75 6.75L5.34 5.34"/><circle cx="12" cy="12" r="9"/></svg>
      <span class="cycles-header-title" id="cyclesModalTitle">CICLURI</span>
      <button class="cycles-close-btn" id="cyclesCloseBtn">✕</button>
    </div>
    <div class="cycles-list" id="cyclesList"></div>
    <div class="cycles-footer">
      <button class="add-cycle-btn" id="addCycleBtn">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><line x1="12" y1="5" x2="12" y2="19"/><line x1="5" y1="12" x2="19" y2="12"/></svg>
        Adaugă ciclu
      </button>
      <span class="cycles-count-lbl" id="cyclesCountLbl">0/6</span>
      <button class="cycles-done-btn" id="cyclesDoneBtn">Închide</button>
    </div>
  </div>
</div>

<!-- ══ OVERLAP WARNING MODAL ══ -->
<div id="overlapModal" class="overlap-overlay">
  <div class="overlap-card">
    <div class="overlap-title">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M10.29 3.86L1.82 18a2 2 0 001.71 3h16.94a2 2 0 001.71-3L13.71 3.86a2 2 0 00-3.42 0z"/><line x1="12" y1="9" x2="12" y2="13"/><line x1="12" y1="17" x2="12.01" y2="17"/></svg>
      Suprapunere detectată
    </div>
    <ul class="overlap-list" id="overlapList"></ul>
    <div class="overlap-note">Programele suprapuse vor rula simultan. Poți corecta sau păstra orarul.</div>
    <button class="overlap-ok-btn" id="overlapOkBtn">Am înțeles — păstrează orarul</button>
  </div>
</div>

<!-- ══ LOGIN MODAL ══ -->
<div id="loginModal" class="modal-overlay">
  <div class="modal-card">
    <div class="modal-header">
      <div class="modal-logo">💧</div>
      <div>
        <div class="modal-title">IRIGARE WEMOS</div>
        <div class="modal-sub">Control Sistem · Autentificare necesară</div>
      </div>
    </div>
    <div class="modal-body">
      <div class="field-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M20 21v-2a4 4 0 00-4-4H8a4 4 0 00-4 4v2"/><circle cx="12" cy="7" r="4"/></svg>
        UTILIZATOR
      </div>
      <input id="loginUser" class="modal-input" type="text" autocomplete="username" spellcheck="false" value="admin"/>

      <div class="field-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
        PAROLĂ
      </div>
      <input id="loginPass" class="modal-input" type="password" autocomplete="current-password"/>

      <div id="loginErr" style="display:none;padding:10px 12px;border-radius:8px;background:var(--red-dim);border:1px solid rgba(255,23,68,.4);color:var(--red);font-size:12px;display:none;align-items:center;gap:8px;margin-top:0;margin-bottom:0">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px;flex-shrink:0"><circle cx="12" cy="12" r="10"/><line x1="12" y1="8" x2="12" y2="12"/><line x1="12" y1="16" x2="12.01" y2="16"/></svg>
        <span id="loginErrText"></span>
      </div>
    </div>
    <div class="modal-footer">
      <button id="loginBtn" class="login-btn">CONECTARE</button>
    </div>
  </div>
</div>

<!-- ══ CHANGE PASSWORD MODAL ══ -->
<div id="changePassModal" class="modal-overlay">
  <div class="modal-card">
    <div class="modal-header">
      <div class="modal-logo">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:28px;height:28px"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
      </div>
      <div>
        <div class="modal-title">SCHIMBĂ PAROLA</div>
        <div class="modal-sub">Autentificare · Modificare acces</div>
      </div>
      <button id="btnCloseChangePass" style="margin-left:auto;background:none;border:none;color:var(--text-secondary);cursor:pointer;padding:4px;line-height:1">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:20px;height:20px"><line x1="18" y1="6" x2="6" y2="18"/><line x1="6" y1="6" x2="18" y2="18"/></svg>
      </button>
    </div>
    <div class="modal-body">
      <div class="field-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
        PAROLĂ CURENTĂ
      </div>
      <input id="pwdCur" type="password" class="modal-input" placeholder="Parola curentă" autocomplete="current-password"/>
      <div class="field-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
        PAROLĂ NOUĂ
      </div>
      <input id="pwdNew" type="password" class="modal-input" placeholder="Parolă nouă (min 4 caractere)" autocomplete="new-password"/>
      <div class="field-label">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0110 0v4"/></svg>
        CONFIRMĂ PAROLA NOUĂ
      </div>
      <input id="pwdNew2" type="password" class="modal-input" placeholder="Confirmă parola nouă" autocomplete="new-password"/>
      <div id="pwdMsg" style="font-size:12px;min-height:18px;color:var(--text-secondary)"></div>
    </div>
    <div class="modal-footer" style="display:flex;gap:10px;align-items:center">
      <button id="btnChangePwd" class="login-btn" style="flex:1">SALVEAZĂ PAROLA</button>
      <button id="btnCancelChangePass" class="admin-btn" style="opacity:.7">Anulează</button>
    </div>
    <p class="info-note" style="padding:0 22px 16px;margin:0">
      La resetare WiFi (GPIO13 ≥3s la boot), parola revine la valoarea implicită.
    </p>
  </div>
</div>

<!-- ══ OTA MODAL ══ -->
<div id="otaModal" class="modal-overlay">
  <div class="modal-card">
    <div class="modal-header">
      <div class="modal-logo">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:28px;height:28px"><polyline points="16 16 12 12 8 16"/><line x1="12" y1="12" x2="12" y2="21"/><path d="M20.39 18.39A5 5 0 0018 9h-1.26A8 8 0 103 16.3"/></svg>
      </div>
      <div>
        <div class="modal-title">ACTUALIZARE FIRMWARE</div>
        <div class="modal-sub">OTA · Upload fișier .bin</div>
      </div>
      <button id="btnCloseOTA" style="margin-left:auto;background:none;border:none;color:var(--text-secondary);cursor:pointer;padding:4px;line-height:1">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:20px;height:20px"><line x1="18" y1="6" x2="6" y2="18"/><line x1="6" y1="6" x2="18" y2="18"/></svg>
      </button>
    </div>
    <div class="modal-body" style="padding-bottom:12px">
      <label for="otaFwFile">
        <div class="ota-file-area" id="otaFileArea">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:28px;height:28px;display:block;margin:0 auto 8px"><polyline points="16 16 12 12 8 16"/><line x1="12" y1="12" x2="12" y2="21"/><path d="M20.39 18.39A5 5 0 0018 9h-1.26A8 8 0 103 16.3"/></svg>
          <span id="otaFileLabel">Selectează fișier .bin</span>
        </div>
      </label>
      <input type="file" id="otaFwFile" accept=".bin" style="display:none"/>
      <div id="otaProgressWrap" style="display:none;height:10px;background:var(--bg3);border-radius:5px;overflow:hidden;margin-top:12px">
        <div id="otaProgressBar" style="height:100%;width:0%;border-radius:5px;background:linear-gradient(90deg,var(--green-dark),var(--green));transition:width .3s ease;box-shadow:0 0 8px rgba(0,230,118,.4)"></div>
      </div>
      <div id="otaStatusMsg" style="font-size:12px;min-height:18px;margin-top:8px;color:var(--text-secondary)"></div>
      <p class="info-note" style="margin-top:6px">Dispozitivul repornește automat după un upload reușit.</p>
    </div>
    <div class="modal-footer" style="display:flex;gap:10px;align-items:center">
      <button id="otaUploadBtn" class="login-btn" style="flex:1" disabled>UPLOAD FIRMWARE</button>
      <button id="btnCancelOTA" class="admin-btn" style="opacity:.7">Anulează</button>
    </div>
  </div>
</div>

<script>
// ══ AUTH ══
const AUTH_DEFAULT_USER = "admin";
const AUTH_DEFAULT_PASS = "admin123";
let inFlight = false;
let lastOkMs = 0;
let lastRtc = "";
let cfg = null;
let lastRS = [], lastMO = [], lastMET = [];

// ══ TOAST ══
function showToast(msg, type, dur){
  const c = document.getElementById("toastContainer"); if(!c) return;
  const t = document.createElement("div");
  t.className = "toast " + (type||"ok");
  const ico = type==="err"?"✕":type==="warn"?"⚠":type==="info"?"ℹ":"✓";
  t.innerHTML = '<span style="font-size:15px;flex-shrink:0">'+ico+'</span><span>'+msg+'</span>';
  c.appendChild(t);
  const dismiss = function(){
    t.classList.add("out");
    setTimeout(function(){ if(t.parentNode) t.parentNode.removeChild(t); }, 320);
  };
  t.addEventListener("click", dismiss);
  setTimeout(dismiss, dur||3500);
}

// ══ NEXT IRRIGATION ══
function _nirParseDow(isoStr){
  const dm = String(isoStr||"").match(/^(\d{4})-(\d{2})-(\d{2})/);
  if(!dm) return -1;
  return new Date(+dm[1],+dm[2]-1,+dm[3]).getDay();
}
function _nirNowMin(isoStr){
  const m = String(isoStr||"").match(/[T ](\d{2}):(\d{2})/);
  return m ? parseInt(m[1])*60+parseInt(m[2]) : -1;
}
function computeNextIrrigation(isoStr){
  if(!cfg||!cfg.relays) return null;
  const todayDow = _nirParseDow(isoStr); if(todayDow<0) return null;
  const nowMin   = _nirNowMin(isoStr);   if(nowMin<0)   return null;
  let best = null;
  cfg.relays.forEach(function(r, idx){
    const lbl   = r.label||("ZONA "+(idx+1));
    const days  = r.days||[];
    (r.cycles||[]).forEach(function(c){
      if(!(c.durationMin>0)) return;
      const sm = c.startMin||0;
      for(let a=0;a<7;a++){
        const dow = (todayDow+a)%7;
        if(!days[dow]) continue;
        const rem = sm + a*1440 - nowMin;
        if(rem<=0) continue;
        if(!best||rem<best.rem) best={lbl,sm,rem,dur:c.durationMin,ahead:a};
        break;
      }
    });
  });
  return best;
}
function computeTodayTotal(isoStr){
  if(!cfg||!cfg.relays) return 0;
  const todayDow = _nirParseDow(isoStr); if(todayDow<0) return 0;
  let tot=0;
  cfg.relays.forEach(function(r){
    if(!(r.days||[])[todayDow]) return;
    (r.cycles||[]).forEach(function(c){ if(c.durationMin>0) tot+=c.durationMin; });
  });
  return tot;
}
function updateNextIrrPanel(isoStr){
  const panel   = document.getElementById("nextIrrPanel");
  const content = document.getElementById("nextIrrContent");
  if(!panel||!content) return;
  const best = computeNextIrrigation(isoStr);
  if(!best){ panel.style.display="none"; return; }
  panel.style.display="";
  const h=Math.floor(best.rem/60), m=best.rem%60;
  const cdStr = best.rem<60 ? m+"min" : h+"h"+(m>0?" "+m+"min":"");
  const whenStr = best.ahead===0?"azi":best.ahead===1?"mâine":"+"+best.ahead+" zile";
  const tot = computeTodayTotal(isoStr);
  content.innerHTML =
    '<div class="next-irr-row">'+
      '<div class="next-irr-time">'+minToHHMM(best.sm)+'</div>'+
      '<div>'+
        '<div class="next-irr-zone">'+best.lbl.replace(/</g,"&lt;")+'</div>'+
        '<div class="next-irr-cd">în '+cdStr+' ('+whenStr+') · '+best.dur+' min</div>'+
      '</div>'+
    '</div>'+
    (tot>0?'<div class="today-total">Total programat azi: <strong style="color:var(--text-primary)">'+tot+' min</strong></div>':'');
}

// ══ NEXT RUN for a single relay ══
function getNextRunForRelay(relayIdx, isoStr){
  if(!cfg||!cfg.relays) return null;
  const r = cfg.relays[relayIdx];
  if(!r||!(r.cycles||[]).length) return null;
  const todayDow = _nirParseDow(isoStr); if(todayDow<0) return null;
  const nowMin   = _nirNowMin(isoStr);   if(nowMin<0)   return null;
  let best=null;
  for(let a=0;a<7;a++){
    const dow=(todayDow+a)%7;
    if(!(r.days||[])[dow]) continue;
    (r.cycles).forEach(function(c){
      const sm=c.startMin||0, rem=sm+a*1440-nowMin;
      if(rem<=0) return;
      if(!best||rem<best.rem) best={sm,rem,ahead:a};
    });
    if(best&&best.ahead===a) break;
  }
  return best;
}

function getAuthHeader(){
  const u = sessionStorage.getItem("auth_user") || "";
  const p = sessionStorage.getItem("auth_pass") || "";
  if(!u || !p) return "";
  return "Basic " + btoa(u + ":" + p);
}
function setAuth(u,p){
  sessionStorage.setItem("auth_user",u);
  sessionStorage.setItem("auth_pass",p);
  sessionStorage.removeItem("loggedOut");
}
function showLoginModal(msg){
  const m = document.getElementById("loginModal");
  const eu = document.getElementById("loginUser");
  if(eu && !eu.value) eu.value = sessionStorage.getItem("auth_user") || AUTH_DEFAULT_USER;
  setLoginErr(msg);
  m.classList.add("open");
}
function hideLoginModal(){
  document.getElementById("loginModal").classList.remove("open");
}
function setLoginErr(msg){
  const e = document.getElementById("loginErr");
  const t = document.getElementById("loginErrText");
  if(msg){ t.textContent = msg; e.style.display = "flex"; }
  else { e.style.display = "none"; }
}
function doLogout(){
  sessionStorage.setItem("loggedOut","1");
  sessionStorage.removeItem("auth_user");
  sessionStorage.removeItem("auth_pass");
  showLoginModal("Te-ai deconectat. Autentificare necesară.");
}
async function tryLogin(){
  const u = (document.getElementById("loginUser")||{}).value || "";
  const p = (document.getElementById("loginPass")||{}).value || "";
  if(!u||!p){ setLoginErr("Completează user și parola."); return; }
  setAuth(u,p);
  try{
    await apiGet("/api/status");
    hideLoginModal();
    refresh();
  } catch(_){
    sessionStorage.setItem("loggedOut","1");
    setLoginErr("Autentificare eșuată. Verifică user/parola.");
  }
}

// ══ API ══
async function apiGet(url){
  const r = await fetch(url, { cache:"no-store", headers:{"Authorization":getAuthHeader()} });
  if(r.status===401){ sessionStorage.setItem("loggedOut","1"); throw {httpStatus:401}; }
  if(!r.ok){ throw new Error(url+" -> "+r.status); }
  return r.json();
}
async function apiPost(url,obj){
  const r = await fetch(url, { method:"POST", headers:{"Authorization":getAuthHeader(),"Content-Type":"application/json"}, body:JSON.stringify(obj) });
  if(r.status===401){ sessionStorage.setItem("loggedOut","1"); throw {httpStatus:401}; }
  if(!r.ok){ let em=url+" -> "+r.status; try{ const j=await r.json(); if(j&&j.err) em=j.err; }catch(_){} const ex=new Error(em); ex.httpStatus=r.status; throw ex; }
  return r.json();
}

// ══ HELPERS ══
const MONTHS = ["Ian","Feb","Mar","Apr","Mai","Iun","Iul","Aug","Sep","Oct","Nov","Dec"];
function parseIsoLocal(s){
  if(!s) return null;
  const m = String(s).match(/^(\d{4})-(\d{2})-(\d{2})[T ](\d{2}):(\d{2}):(\d{2})/);
  if(!m) return null;
  return new Date(+m[1],+m[2]-1,+m[3],+m[4],+m[5],+m[6]);
}
function fmtDate(s){
  const m=String(s).match(/^(\d{4})-(\d{2})-(\d{2})/);
  if(!m) return s;
  return m[3]+"-"+MONTHS[parseInt(m[2],10)-1]+"-"+m[1];
}
function fmtTime(s){
  const m=String(s).match(/[T ](\d{2}:\d{2}:\d{2})/);
  return m ? m[1] : "";
}
function pad2(n){ return (n<10?"0":"")+n; }
function minToHHMM(m){ return pad2(Math.floor(m/60))+":"+pad2(m%60); }
function hhmmToMin(s){
  const m=String(s||"").match(/^(\d{1,2}):(\d{2})$/);
  if(!m) return 0;
  return Math.min(23,+m[1])*60 + Math.min(59,+m[2]);
}
function dayLabel(d){ return ["Du","Lu","Ma","Mi","Jo","Vi","Sâ"][d]||"?"; }
function rssiToLevel(r){
  if(r>-55) return 4; if(r>-67) return 3; if(r>-75) return 2; if(r>-85) return 1; return 0;
}
function rssiLabel(r){
  if(r>-55) return "Excelent"; if(r>-67) return "Bun"; if(r>-75) return "Slab"; return "Critic";
}
function rssiColor(r){
  if(r>-55) return "var(--green)"; if(r>-67) return "#76FF03";
  if(r>-75) return "var(--amber)"; return "var(--red)";
}
function soilColor(p){
  if(p<20) return "var(--red)"; if(p<40) return "var(--amber)"; if(p<70) return "var(--green)"; return "var(--blue)";
}
function soilLabel(p){
  if(p<20) return "USCAT"; if(p<40) return "SCĂZUT"; if(p<70) return "OPTIM"; return "SATURAT";
}
function tempColor(t){
  if(t==null) return "var(--text-secondary)";
  if(t<10) return "var(--blue)"; if(t<30) return "var(--green)"; return "var(--red)";
}

// ══ WIFI SIGNAL ══
function updateWifiMeter(rssi, ssid){
  const lvl = rssiToLevel(rssi);
  const c = rssiColor(rssi);
  const meter = document.getElementById("wifiMeter");
  if(meter){
    const bars = meter.querySelectorAll(".wifi-bar");
    bars.forEach((b,i)=>{
      const active = i < lvl;
      b.style.background = active ? c : "var(--bg3)";
      b.style.color = active ? c : "transparent";
      if(active) b.classList.add("active"); else b.classList.remove("active");
    });
  }
  const rv = document.getElementById("rssiVal"); if(rv) rv.textContent = rssi;
  const rl = document.getElementById("rssiLabel"); if(rl){ rl.textContent = rssiLabel(rssi); rl.style.color = c; }
  const sl = document.getElementById("ssidLabel"); if(sl) sl.textContent = ssid||"";
}

// ══ LIVE BADGE ══
function updateLiveBadge(live, ageSec){
  const b = document.getElementById("liveBadge");
  if(!b) return;
  if(live){
    b.className = "live-badge live";
    b.innerHTML = '<span class="dot" style="background:var(--green);box-shadow:0 0 6px rgba(0,230,118,.6)"></span>ACTIV';
  } else {
    b.className = "live-badge stale";
    b.innerHTML = '<span class="dot" style="background:var(--red)"></span>OPRIT';
  }
}

// ══ RELAY DOTS (Status tab) ══
function buildRelayDots(states, manuals){
  const root = document.getElementById("relayDots"); if(!root) return;
  root.innerHTML = "";
  const n = Array.isArray(states) ? states.length : 0;
  for(let i=0;i<n;i++){
    const on = !!states[i];
    const manual = Array.isArray(manuals) ? !!manuals[i] : false;
    const d = document.createElement("div");
    d.className = "relay-dot" + (on?" on":"") + (manual?" manual":"");
    d.innerHTML = `${i+1}<div class="manual-dot"></div>`;
    root.appendChild(d);
  }
}

// ══ RELAY ROWS (Control tab) ══
function buildRelayRows(states, manuals, endTimes){
  const root = document.getElementById("relayRows"); if(!root) return;
  root.innerHTML = "";
  const n = Array.isArray(states) ? states.length : 0;
  let active = 0;
  for(let i=0;i<n;i++){
    const on = !!states[i];
    const manual = Array.isArray(manuals) ? !!manuals[i] : false;
    if(on) active++;
    const label = (cfg&&cfg.relays&&cfg.relays[i]&&cfg.relays[i].label) ? cfg.relays[i].label : "ZONA "+(i+1);
    const safeLbl = label.replace(/</g,"&lt;");

    const rowClass = on ? (manual?"on manual":"on") : (manual?"manual-off":"");
    const modeText = manual ? "MAN" : "AUTO";
    const modeCls  = manual ? "mode-badge manual" : "mode-badge";

    const row = document.createElement("div");
    row.className = "relay-row " + rowClass;
    row.setAttribute("data-id", i);
    row.setAttribute("data-on", on?"1":"0");
    row.setAttribute("data-manual", manual?"1":"0");
    const nxt = (!on && lastRtc) ? getNextRunForRelay(i, lastRtc) : null;
    const nxtBadge = nxt ? '<span class="next-run-badge">▶ '+minToHHMM(nxt.sm)+'</span>' : '';
    row.innerHTML = `
      <div class="relay-num">${i+1}</div>
      <div class="relay-label">${safeLbl}${getTimerBadge(i, endTimes)}${nxtBadge}</div>
      <span class="${modeCls}">${modeText}</span>
      <button class="auto-btn" data-id="${i}" onclick="event.stopPropagation();doAuto(${i})">↺</button>
      <div class="toggle-sw"><div class="toggle-knob" data-label="${on?'ON':'OFF'}"></div></div>
    `;
    row.addEventListener("click", function(){ doToggle(i, on, manual); });
    root.appendChild(row);
  }
  // summary
  const ac = document.getElementById("activeCount"); if(ac) ac.textContent = active;
  const tc = document.getElementById("totalCount"); if(tc) tc.textContent = "/"+n;
  const anyManual = Array.isArray(manuals) ? manuals.some(v=>!!v) : false;
  const cb = document.getElementById("controlModeBadge");
  if(cb){
    if(anyManual){
      cb.innerHTML = '<span class="dot" style="background:var(--amber)"></span>MANUAL ACTIV';
      cb.style.background = "rgba(255,171,0,.1)";
      cb.style.borderColor = "rgba(255,171,0,.4)";
      cb.style.color = "var(--amber)";
    } else {
      cb.innerHTML = '<span class="dot" style="background:var(--green)"></span>MOD AUTO';
      cb.style.background = "rgba(0,230,118,.1)";
      cb.style.borderColor = "rgba(0,230,118,.4)";
      cb.style.color = "var(--green)";
    }
  }
}
// ══ MANUAL TIMER ══
let mtRelayId = -1, mtDurMin = 15;
const MT_MIN = 1, MT_MAX = 120, MT_STEP = 1;

function openManualTimer(id, label){
  mtRelayId = id; mtDurMin = 15;
  const nm = document.getElementById("mtRelayName"); if(nm) nm.textContent = label;
  const dv = document.getElementById("mtDurVal"); if(dv) dv.textContent = mtDurMin;
  // Reset presets: select 15min, hide custom row
  document.querySelectorAll(".timer-preset-btn").forEach(function(b){
    const min = parseInt(b.getAttribute("data-min"));
    b.classList.toggle("sel", min===15);
  });
  const dr = document.getElementById("mtDurRow"); if(dr) dr.style.display="none";
  document.getElementById("mtModal").classList.add("open");
}
function closeMtModal(){ document.getElementById("mtModal").classList.remove("open"); mtRelayId=-1; }
function updateMtDur(delta){
  mtDurMin = Math.max(MT_MIN, Math.min(MT_MAX, mtDurMin + delta));
  const dv = document.getElementById("mtDurVal"); if(dv) dv.textContent = mtDurMin;
}
async function startManualWithTimer(withTimer){
  if(mtRelayId < 0){ closeMtModal(); return; }
  const id = mtRelayId;
  closeMtModal();
  try{ await apiPost("/api/relay", {id:id, on:true, mode:"manual", durationMin: withTimer ? mtDurMin : 0}); } catch(_){}
  refresh();
}
function getTimerBadge(id, remSecs){
  if(!remSecs || !remSecs[id]) return "";
  const rem = remSecs[id];
  if(rem <= 0) return "";
  const m = Math.floor(rem/60), s = rem%60;
  return '<span class="timer-badge">⏱ ' + (m>0 ? m+"m " : "") + s + "s</span>";
}

async function doToggle(id, currentOn, isManual){
  if(!currentOn){
    // Turning ON: show timer modal
    const label = (cfg&&cfg.relays&&cfg.relays[id]&&cfg.relays[id].label) ? cfg.relays[id].label : "ZONA "+(id+1);
    openManualTimer(id, label);
  } else {
    // Turning OFF
    try{ await apiPost("/api/relay", {id:id, on:false, mode:"manual"}); } catch(_){}
    refresh();
  }
}
async function doAuto(id){
  try{ await apiPost("/api/relay", {id:id, mode:"auto"}); }
  catch(_){}
}
async function doAllOff(){
  const btn = document.getElementById("btnAllOff");
  if(btn) btn.disabled = true;
  const n = (cfg&&cfg.relays) ? cfg.relays.length : 8;
  try{
    for(let i=0;i<n;i++){
      await apiPost("/api/relay", {id:i, mode:"auto"});
    }
  } catch(_){}
  if(btn) btn.disabled = false;
  refresh();
}

// ══ DIRTY FLAG (schedule changes) ══
let schedDirty = false;
function markDirty(){
  schedDirty = true;
  const sb = document.getElementById("savebar");
  if(sb){
    const schedTab = document.querySelector(".tab-btn[data-tab='schedule']");
    if(schedTab && schedTab.classList.contains("active")) sb.style.display = "block";
  }
}
function clearDirty(){ schedDirty = false; }

// ══ SCHEDULE CARDS ══
// ══ SCHEDULE CARDS ══
function buildScheduleCards(){
  const root = document.getElementById("scheduleCards"); if(!root||!cfg) return;
  const sb = document.getElementById("savebar");
  if(sb){
    const schedTab = document.querySelector(".tab-btn[data-tab='schedule']");
    sb.style.display = (schedTab && schedTab.classList.contains("active") && schedDirty) ? "block" : "none";
  }
  root.innerHTML = "";
  const relays = cfg.relays||[];
  relays.forEach(function(r, idx){
    if(!r.cycles) r.cycles = [];
    const card = document.createElement("div");
    card.className = "schedule-card";
    const safeLbl = (r.label||"ZONA "+(idx+1)).replace(/"/g,"&quot;");
    const cycles = r.cycles;
    const hasCycles = cycles.length > 0;
    const sortedC = cycles.slice().sort((a,b)=>(a.startMin||0)-(b.startMin||0));
    const timesStr = hasCycles ? sortedC.map(c=>minToHHMM(c.startMin||0)).join(' · ') : '—';
    const activeDays = (r.days||[]).filter(Boolean).length;
    const daysAbbr = activeDays>0 ? (r.days||[]).map((on,d)=>on?dayLabel(d):null).filter(Boolean).join(' ') : '–';
    const summary = hasCycles ? daysAbbr+' | '+timesStr : daysAbbr;
    const conflict = hasCycles && hasConflict(idx);

    // Copy-zone popup options
    const relaysLen = (cfg.relays||[]).length;
    let copyItems='';
    for(let ci=0;ci<relaysLen;ci++){
      if(ci===idx) continue;
      const tLbl=(cfg.relays[ci].label||'ZONA '+(ci+1)).replace(/</g,'&lt;');
      copyItems+=`<div class="copy-zone-item" onclick="copyZoneTo(${idx},${ci},this)">→ ${tLbl}</div>`;
    }

    let daysHtml = '<div class="days-row">';
    for(let d=0;d<7;d++){
      const act = (r.days&&r.days[d]) ? "active" : "";
      daysHtml += `<div class="day-chip ${act}" data-r="${idx}" data-d="${d}" onclick="toggleDay(${idx},${d},this)">${dayLabel(d)}</div>`;
    }
    daysHtml += `<span class="day-count ${activeDays>0?"has-days":""}" id="dayCount_${idx}">${activeDays}/7</span></div>`;

    card.innerHTML = `
      <div class="sch-row1">
        <div class="sch-badge">${idx+1}</div>
        <input class="sch-input" id="lb_${idx}" maxlength="24" value="${safeLbl}" placeholder="ZONA ${idx+1}" oninput="markDirty()"/>
        <button class="gear-btn" onclick="openCyclesModal(${idx})" title="Configurare cicluri">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="3"/><path d="M19.07 4.93l-1.41 1.41M5.34 18.66l-1.41 1.41M20 12h-2M6 12H4M18.66 18.66l-1.41-1.41M6.75 6.75L5.34 5.34"/><circle cx="12" cy="12" r="9"/></svg>
          <span class="cycle-count-badge ${hasCycles?"has-cycles":""}" id="cycleBadge_${idx}">${cycles.length}/6</span>
        </button>
        ${conflict?'<span class="conflict-tag" title="Suprapunere detectată">⚠ SUPRAP.</span>':''}
        <div style="position:relative">
          <button class="copy-zone-btn" id="copyBtn_${idx}" onclick="toggleCopyPopup(${idx})" title="Copiază program în altă zonă">
            <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:11px;height:11px"><rect x="9" y="9" width="13" height="13" rx="2"/><path d="M5 15H4a2 2 0 01-2-2V4a2 2 0 012-2h9a2 2 0 012 2v1"/></svg>Copiază
          </button>
          <div class="copy-zone-popup" id="copyPopup_${idx}">${copyItems}</div>
        </div>
      </div>
      <div class="sch-summary" id="schSummary_${idx}">${summary}</div>
      ${daysHtml}
    `;
    root.appendChild(card);
  });
}
function toggleDay(relayIdx, dayIdx, el){
  if(!cfg||!cfg.relays) return;
  cfg.relays[relayIdx].days[dayIdx] = !cfg.relays[relayIdx].days[dayIdx];
  el.classList.toggle("active", cfg.relays[relayIdx].days[dayIdx]);
  const cnt = document.getElementById("dayCount_"+relayIdx);
  if(cnt){
    const n = cfg.relays[relayIdx].days.filter(Boolean).length;
    cnt.textContent = n+"/7";
    cnt.className = "day-count" + (n>0?" has-days":"");
  }
  markDirty();
}
function updateCycleBadge(relayIdx){
  const r = cfg&&cfg.relays&&cfg.relays[relayIdx]; if(!r) return;
  const cycles = r.cycles||[];
  const badge = document.getElementById("cycleBadge_"+relayIdx);
  if(badge){ badge.textContent=cycles.length+"/6"; badge.className="cycle-count-badge"+(cycles.length>0?" has-cycles":""); }
  const sum = document.getElementById("schSummary_"+relayIdx);
  if(sum){
    const hasCycles = cycles.length>0;
    const activeDays = (r.days||[]).filter(Boolean).length;
    const daysAbbr = activeDays>0 ? (r.days||[]).map((on,d)=>on?dayLabel(d):null).filter(Boolean).join(' ') : '–';
    const timesStr = hasCycles ? cycles.slice().sort((a,b)=>(a.startMin||0)-(b.startMin||0)).map(c=>minToHHMM(c.startMin||0)).join(' · ') : '—';
    sum.textContent = hasCycles ? daysAbbr+' | '+timesStr : daysAbbr;
  }
  // Update conflict badge visibility
  const conflict = cycles.length>0 && hasConflict(relayIdx);
  const card = sum ? sum.closest('.schedule-card') : null;
  if(card){
    let ct = card.querySelector('.conflict-tag');
    if(conflict && !ct){
      ct = document.createElement('span');
      ct.className='conflict-tag'; ct.title='Suprapunere detectată'; ct.textContent='⚠ SUPRAP.';
      const gearBtn = card.querySelector('.gear-btn');
      if(gearBtn) gearBtn.insertAdjacentElement('afterend', ct);
    } else if(!conflict && ct){ ct.remove(); }
  }
}

// ══ COPY ZONE ══
function toggleCopyPopup(idx){
  const popup = document.getElementById("copyPopup_"+idx); if(!popup) return;
  const isOpen = popup.classList.contains("open");
  document.querySelectorAll('.copy-zone-popup.open').forEach(function(p){ p.classList.remove('open'); });
  if(!isOpen) popup.classList.add("open");
}
function copyZoneTo(srcIdx, dstIdx, el){
  if(!cfg||!cfg.relays) return;
  const src = cfg.relays[srcIdx], dst = cfg.relays[dstIdx];
  if(!src||!dst) return;
  dst.days = (src.days||[]).slice();
  dst.cycles = (src.cycles||[]).map(function(c){ return {startMin:c.startMin||0, durationMin:c.durationMin||1}; });
  const popup = el ? el.closest('.copy-zone-popup') : null;
  if(popup) popup.classList.remove('open');
  buildScheduleCards();
  markDirty();
  const srcLbl = src.label||('ZONA '+(srcIdx+1));
  const dstLbl = dst.label||('ZONA '+(dstIdx+1));
  showToast('Program copiat din '+srcLbl+' în '+dstLbl, 'info');
}
document.addEventListener('click', function(e){
  if(!e.target.closest('.copy-zone-btn')&&!e.target.closest('.copy-zone-popup')){
    document.querySelectorAll('.copy-zone-popup.open').forEach(function(p){ p.classList.remove('open'); });
  }
});

// ══ CONFLICT CHECK (inline badge) ══
function hasConflict(relayIdx){
  if(!cfg||!cfg.relays) return false;
  const rA=cfg.relays[relayIdx];
  for(let ci=0;ci<(rA.cycles||[]).length;ci++){
    const cA=rA.cycles[ci];
    if(!(cA.durationMin>0)) continue;
    const iA=getCycleIntervals(cA, rA.days||[]);
    for(let rj=0;rj<cfg.relays.length;rj++){
      const rB=cfg.relays[rj];
      for(let cj=0;cj<(rB.cycles||[]).length;cj++){
        if(rj===relayIdx&&cj===ci) continue;
        const cB=rB.cycles[cj]; if(!(cB.durationMin>0)) continue;
        const iB=getCycleIntervals(cB, rB.days||[]);
        if(iA.some(function(a){ return iB.some(function(b){ return ivOverlap(a,b); }); })) return true;
      }
    }
  }
  return false;
}

// ══ CYCLES MODAL ══
let cmRelayIdx = -1;
function openCyclesModal(relayIdx){
  if(!cfg||!cfg.relays) return;
  cmRelayIdx = relayIdx;
  const r = cfg.relays[relayIdx];
  if(!r.cycles) r.cycles = [];
  const titleEl = document.getElementById("cyclesModalTitle");
  if(titleEl) titleEl.textContent = "CICLURI — " + (r.label||"RELEU "+(relayIdx+1)).toUpperCase();
  renderCyclesList();
  const mo = document.getElementById("cyclesModal"); if(mo) mo.classList.add("open");
}
function closeCyclesModal(){
  const mo = document.getElementById("cyclesModal"); if(mo) mo.classList.remove("open");
  if(cmRelayIdx>=0) updateCycleBadge(cmRelayIdx);
  cmRelayIdx = -1;
}
function renderCyclesList(){
  const list = document.getElementById("cyclesList");
  const addBtn = document.getElementById("addCycleBtn");
  const countLbl = document.getElementById("cyclesCountLbl");
  if(!list||cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles) r.cycles = [];
  r.cycles.sort((a,b)=>(a.startMin||0)-(b.startMin||0));
  const n = r.cycles.length;
  if(addBtn){ addBtn.disabled = n>=6; }
  if(countLbl){ countLbl.textContent=n+"/6"; countLbl.className="cycles-count-lbl"+(n>0?" has-cycles":""); }
  list.innerHTML = "";
  if(n===0){
    list.innerHTML='<div style="text-align:center;padding:18px 0;font-size:12px;color:var(--text-dim)">Niciun ciclu definit</div>';
    return;
  }
  r.cycles.forEach(function(c, ci){
    const row = document.createElement("div");
    row.className = "cycle-row";
    row.innerHTML = `
      <span class="cycle-idx">#${ci+1}</span>
      <button class="cycle-time-btn" onclick="openCycleTimePicker(${ci})" title="Schimbă ora">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>
        ${minToHHMM(c.startMin||0)}
      </button>
      <div class="cycle-dur-wrap">
        <button class="cycle-dur-btn" onclick="changeCycleDur(${ci},-1)" ${(c.durationMin||0)<=1?"disabled":""}>−</button>
        <input class="cycle-dur-input" type="number" min="1" max="1440" value="${c.durationMin||1}"
          onchange="applyCycleDur(${ci},this.value)" onblur="applyCycleDur(${ci},this.value)"/>
        <span class="cycle-dur-unit">min</span>
      </div>
      <button class="cycle-del-btn" onclick="deleteCycle(${ci})" title="Șterge ciclu">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><line x1="18" y1="6" x2="6" y2="18"/><line x1="6" y1="6" x2="18" y2="18"/></svg>
      </button>
    `;
    list.appendChild(row);
  });
}
function addCycleToModal(){
  if(cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles) r.cycles = [];
  if(r.cycles.length>=6) return;
  r.cycles.push({startMin:0, durationMin:15});
  r.cycles.sort((a,b)=>(a.startMin||0)-(b.startMin||0));
  renderCyclesList();
  markDirty();
}
function deleteCycle(ci){
  if(cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles) return;
  r.cycles.splice(ci,1);
  renderCyclesList();
  markDirty();
}
function changeCycleDur(ci, delta){
  if(cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles||ci>=r.cycles.length) return;
  const c = r.cycles[ci];
  c.durationMin = Math.max(1, Math.min(1440, (c.durationMin||1)+delta));
  renderCyclesList();
  checkOverlaps(cmRelayIdx, c);
  markDirty();
}
function applyCycleDur(ci, val){
  if(cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles||ci>=r.cycles.length) return;
  const v = Math.max(1, Math.min(1440, parseInt(val,10)||1));
  r.cycles[ci].durationMin = v;
  const cycRef = r.cycles[ci];
  renderCyclesList();
  checkOverlaps(cmRelayIdx, cycRef);
  markDirty();
}

// ══ TIME PICKER (extended for cycles) ══
let tpRelayIdx = -1, tpCycleIdx = -1;
function openCycleTimePicker(ci){
  if(cmRelayIdx<0||!cfg||!cfg.relays) return;
  const r = cfg.relays[cmRelayIdx];
  if(!r.cycles||ci>=r.cycles.length) return;
  tpRelayIdx = cmRelayIdx; tpCycleIdx = ci;
  const inp = document.getElementById("tpInput");
  if(inp) inp.value = minToHHMM(r.cycles[ci].startMin||0);
  const mo = document.getElementById("tpModal");
  if(mo){ mo.classList.add("open"); setTimeout(function(){ if(inp) inp.focus(); },80); }
}
function closeTimePicker(){
  document.getElementById("tpModal").classList.remove("open");
  tpRelayIdx=-1; tpCycleIdx=-1;
}
function confirmTimePicker(){
  const inp = document.getElementById("tpInput");
  const val = inp ? inp.value : "";
  const min = hhmmToMin(val);
  if(tpCycleIdx>=0 && tpRelayIdx>=0 && cfg && cfg.relays){
    const r = cfg.relays[tpRelayIdx];
    if(r.cycles && tpCycleIdx<r.cycles.length){
      r.cycles[tpCycleIdx].startMin = min;
      const cycRef = r.cycles[tpCycleIdx];
      const ri = tpRelayIdx;
      closeTimePicker();
      renderCyclesList();
      checkOverlaps(ri, cycRef);
      markDirty();
    } else { closeTimePicker(); }
  } else { closeTimePicker(); }
}

// ══ OVERLAP DETECTION ══
const DAY_NAMES = ['Duminică','Luni','Marți','Miercuri','Joi','Vineri','Sâmbătă'];
function getCycleIntervals(cycle, days){
  const iv = [];
  if(!cycle||!cycle.durationMin||cycle.durationMin<=0) return iv;
  const start = cycle.startMin||0;
  const dur = Math.min(cycle.durationMin, 1440);
  const wraps = (start+dur)>=1440;
  const endOff = (start+dur)%1440;
  for(let d=0;d<7;d++){
    if(!days[d]) continue;
    if(!wraps){
      iv.push({day:d, start:start, end:start+dur});
    } else {
      iv.push({day:d, start:start, end:1440});
      const nd=(d+1)%7;
      if(days[nd]) iv.push({day:nd, start:0, end:endOff});
    }
  }
  return iv;
}
function ivOverlap(a,b){ return a.day===b.day && a.start<b.end && b.start<a.end; }
function checkOverlaps(relayIdx, editedCycleRef){
  if(!cfg||!cfg.relays||!editedCycleRef) return;
  const editedRelay = cfg.relays[relayIdx]; if(!editedRelay) return;
  const editedIvs = getCycleIntervals(editedCycleRef, editedRelay.days||[]);
  if(!editedIvs.length) return;
  const raw = [];
  cfg.relays.forEach(function(relay, rIdx){
    (relay.cycles||[]).forEach(function(cycle){
      if(cycle===editedCycleRef) return;
      if(!cycle.durationMin||cycle.durationMin<=0) return;
      const ivs = getCycleIntervals(cycle, relay.days||[]);
      editedIvs.forEach(function(ei){ ivs.forEach(function(iv){
        if(ivOverlap(ei,iv)) raw.push({relay:rIdx+1, startMin:cycle.startMin||0, day:iv.day});
      });});
    });
  });
  if(!raw.length) return;
  const groups={};
  raw.forEach(function(c){
    const k=c.relay+"_"+c.startMin;
    if(!groups[k]) groups[k]={relay:c.relay,startMin:c.startMin,days:[]};
    if(!groups[k].days.includes(c.day)) groups[k].days.push(c.day);
  });
  const msgs = Object.values(groups).map(function(g){
    return 'Releu '+g.relay+' \u2014 '+minToHHMM(g.startMin)+' \u2014 '+g.days.sort((a,b)=>a-b).map(d=>DAY_NAMES[d]).join(', ');
  });
  showOverlapWarning(msgs);
}
function showOverlapWarning(msgs){
  const list=document.getElementById("overlapList");
  if(list) list.innerHTML=msgs.map(m=>`<li>${m}</li>`).join('');
  const mo=document.getElementById("overlapModal"); if(mo) mo.classList.add("open");
}
function closeOverlapWarning(){
  const mo=document.getElementById("overlapModal"); if(mo) mo.classList.remove("open");
}

async function saveAll(){
  const btn = document.getElementById("btnSave"); if(btn) btn.disabled = true;
  try{
    if(!cfg||!cfg.relays) return;
    cfg.relays.forEach(function(r,i){
      const lb = document.getElementById("lb_"+i); if(lb) r.label = lb.value.trim()||r.label;
    });
    await apiPost("/api/schedule", cfg);
    clearDirty();
    showToast("Programările au fost salvate!", "ok");
    showSchedMsg(false, "");
  } catch(e){
    showToast("Eroare la salvare: "+(e&&e.message||e), "err");
    showSchedMsg(false, "");
  } finally {
    if(btn) btn.disabled = false;
  }
}
function showSchedMsg(ok, txt){
  const el = document.getElementById("schedMsg"); if(!el) return;
  if(!txt){ el.innerHTML=""; return; }
  el.innerHTML = `<div class="msg-box ${ok?"ok":"err"}">`+
    `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2">`+
    (ok?`<polyline points="20 6 9 17 4 12"/>`:`<circle cx="12" cy="12" r="10"/><line x1="12" y1="8" x2="12" y2="12"/><line x1="12" y1="16" x2="12.01" y2="16"/>`)+
    `</svg><span>${txt}</span></div>`;
}

// ══ XLSX EXPORT ══
function crc32bytes(data){
  let c=-1;
  for(let i=0;i<data.length;i++){
    let b=data[i];
    for(let j=0;j<8;j++){const x=(c^b)&1;c=(c>>>1)^(x?0xEDB88320:0);b>>>=1;}
  }
  return(~c)>>>0;
}
function buildZip(files){
  const enc=new TextEncoder();
  const parts=[];
  const cds=[];
  let off=0;
  for(const f of files){
    const name=enc.encode(f.name);
    const data=f.data instanceof Uint8Array?f.data:enc.encode(f.data);
    const crc=crc32bytes(data);
    const lh=new Uint8Array(30+name.length);
    const lv=new DataView(lh.buffer);
    lv.setUint32(0,0x04034b50,true);lv.setUint16(4,20,true);lv.setUint16(6,0,true);
    lv.setUint16(8,0,true);lv.setUint16(10,0,true);lv.setUint16(12,0,true);
    lv.setUint32(14,crc,true);lv.setUint32(18,data.length,true);lv.setUint32(22,data.length,true);
    lv.setUint16(26,name.length,true);lv.setUint16(28,0,true);
    lh.set(name,30);
    const cd=new Uint8Array(46+name.length);
    const cv=new DataView(cd.buffer);
    cv.setUint32(0,0x02014b50,true);cv.setUint16(4,20,true);cv.setUint16(6,20,true);
    cv.setUint16(8,0,true);cv.setUint16(10,0,true);cv.setUint16(12,0,true);cv.setUint16(14,0,true);
    cv.setUint32(16,crc,true);cv.setUint32(20,data.length,true);cv.setUint32(24,data.length,true);
    cv.setUint16(28,name.length,true);cv.setUint16(30,0,true);cv.setUint16(32,0,true);
    cv.setUint16(34,0,true);cv.setUint16(36,0,true);cv.setUint32(38,0,true);cv.setUint32(42,off,true);
    cd.set(name,46);
    parts.push(lh,data); cds.push(cd);
    off+=lh.length+data.length;
  }
  const cdOff=off, cdSz=cds.reduce((s,c)=>s+c.length,0);
  const eocd=new Uint8Array(22);
  const ev=new DataView(eocd.buffer);
  ev.setUint32(0,0x06054b50,true);ev.setUint16(4,0,true);ev.setUint16(6,0,true);
  ev.setUint16(8,files.length,true);ev.setUint16(10,files.length,true);
  ev.setUint32(12,cdSz,true);ev.setUint32(16,cdOff,true);ev.setUint16(20,0,true);
  const all=[...parts,...cds,eocd];
  const total=all.reduce((s,a)=>s+a.length,0);
  const out=new Uint8Array(total);let p=0;
  for(const a of all){out.set(a,p);p+=a.length;}
  return out;
}
function downloadScheduleXLSX(){
  if(!cfg||!cfg.relays){alert('Datele de configurare nu sunt disponibile. Așteptați încărcarea paginii.');return;}
  const enc=new TextEncoder();
  const relays=cfg.relays;
  const DAY_L=['D','L','M','Mi','J','V','S'];
  const DAY_F=['Duminică','Luni','Marți','Miercuri','Joi','Vineri','Sâmbătă'];
  function xe(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}
  function hhmm(m){const t=((m||0)+1440)%1440;return String(Math.floor(t/60)).padStart(2,'0')+':'+String(t%60).padStart(2,'0');}
  function getIvs(cycle,days){
    const iv=[];if(!cycle||!(cycle.durationMin>0))return iv;
    const s=cycle.startMin||0,dur=Math.min(cycle.durationMin,1440),w=(s+dur)>=1440,e=(s+dur)%1440;
    for(let d=0;d<7;d++){
      if(!days[d])continue;
      if(!w)iv.push({day:d,s,e:s+dur});
      else{iv.push({day:d,s,e:1440});const nd=(d+1)%7;if(days[nd])iv.push({day:nd,s:0,e});}
    }
    return iv;
  }
  function ivOk(a,b){return a.day===b.day&&a.s<b.e&&b.s<a.e;}
  function getConflicts(ri,ci){
    const rA=relays[ri],cA=(rA.cycles||[])[ci];if(!cA)return[];
    const iA=getIvs(cA,rA.days||[]);
    const out=[];
    for(let rj=0;rj<relays.length;rj++){
      const rB=relays[rj];
      for(let cj=0;cj<(rB.cycles||[]).length;cj++){
        if(ri===rj&&ci===cj)continue;
        const cB=rB.cycles[cj];
        const iB=getIvs(cB,rB.days||[]);
        const days=[];
        iA.forEach(a=>iB.forEach(b=>{if(ivOk(a,b)&&!days.includes(b.day))days.push(b.day);}));
        if(days.length)out.push(`R${rj+1} ${hhmm(cB.startMin)} (${days.sort((a,b)=>a-b).map(d=>DAY_L[d]).join(',')}) — zi: ${days.sort((a,b)=>a-b).map(d=>DAY_F[d]).join(', ')}`);
      }
    }
    return out;
  }
  // Build rows
  let ri=1;
  const COLS='ABCDEFGH'.split('');
  function sc(ci,val,s,num){
    const r=`${COLS[ci]}${ri}`;
    if(num)return`<c r="${r}" s="${s}"><v>${val}</v></c>`;
    return`<c r="${r}" s="${s}" t="inlineStr"><is><t>${xe(String(val))}</t></is></c>`;
  }
  function row(...cells){const r=`<row r="${ri}">${cells.join('')}</row>\n`;ri++;return r;}
  function emptyRow(){ri++;return`<row r="${ri-1}"/>\n`;}
  let sd='';
  // Title
  sd+=`<row r="${ri}"><c r="A${ri}" s="4" t="inlineStr"><is><t>PROGRAM IRIGARE — ${new Date().toLocaleDateString('ro-RO')}</t></is></c></row>\n`;ri++;
  sd+=emptyRow();
  // Header
  const hdrs=['Releu','Denumire','Zile active','Ciclu #','Ora start','Durată (min)','Ora sfârșit','Suprapunere cu'];
  sd+=row(...hdrs.map((h,i)=>sc(i,h,1)));
  // Data rows
  for(let r=0;r<relays.length;r++){
    const rl=relays[r];
    const daysStr=(rl.days||[]).map((on,d)=>on?DAY_L[d]:null).filter(Boolean).join(' ');
    const cycles=(rl.cycles||[]).slice().sort((a,b)=>(a.startMin||0)-(b.startMin||0));
    if(!cycles.length){
      sd+=row(sc(0,r+1,2,true),sc(1,rl.label||'RELEU '+(r+1),2),sc(2,daysStr||'—',2),sc(3,'—',2),sc(4,'—',2),sc(5,'—',2),sc(6,'—',2),sc(7,'',2));
      continue;
    }
    cycles.forEach((c,sortCi)=>{
      const origCi=(rl.cycles||[]).indexOf(c);
      const cf=getConflicts(r,origCi);
      const hasC=cf.length>0,s=hasC?3:2;
      const endM=((c.startMin||0)+(c.durationMin||0))%1440;
      sd+=row(sc(0,r+1,s,true),sc(1,rl.label||'RELEU '+(r+1),s),sc(2,daysStr||'—',s),sc(3,sortCi+1,s,true),sc(4,hhmm(c.startMin),s),sc(5,c.durationMin||0,s,true),sc(6,hhmm(endM),s),sc(7,cf.join(' | ')||'',s));
    });
  }
  // Overlaps section
  const allConf=[];
  for(let r=0;r<relays.length;r++){
    const rl=relays[r];
    (rl.cycles||[]).forEach((c,ci)=>{
      const cf=getConflicts(r,ci);
      if(cf.length)allConf.push({r,rl,ci,c,cf});
    });
  }
  if(allConf.length){
    sd+=emptyRow();
    sd+=`<row r="${ri}"><c r="A${ri}" s="4" t="inlineStr"><is><t>SUPRAPUNERI DETECTATE</t></is></c></row>\n`;ri++;
    const oh=['Releu','Denumire','Ciclu #','Ora start','Durată (min)','Ora sfârșit','Suprapunere cu'];
    sd+=row(...oh.map((h,i)=>sc(i,h,1)));
    allConf.forEach(({r,rl,ci,c,cf})=>{
      const endM=((c.startMin||0)+(c.durationMin||0))%1440;
      sd+=row(sc(0,r+1,5,true),sc(1,rl.label||'RELEU '+(r+1),5),sc(2,ci+1,5,true),sc(3,hhmm(c.startMin),5),sc(4,c.durationMin||0,5,true),sc(5,hhmm(endM),5),sc(6,cf.join(' | '),5));
    });
  }
  // XLSX XML files
  const ct=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/></Types>`;
  const rels=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>`;
  const wb=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="Program Irigare" sheetId="1" r:id="rId1"/></sheets></workbook>`;
  const wbr=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/></Relationships>`;
  const styles=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><fonts count="5"><font><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="13"/><name val="Calibri"/><color rgb="FF1B5E20"/></font><font><sz val="10"/><name val="Calibri"/><color rgb="FFB71C1C"/></font><font><b/><sz val="11"/><name val="Calibri"/><color rgb="FF0D47A1"/></font></fonts><fills count="7"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill><fill><patternFill patternType="solid"><fgColor rgb="FFC8E6C9"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFFFEBEE"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFFFF9C4"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFE8F5E9"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFE3F2FD"/></patternFill></fill></fills><borders count="2"><border><left/><right/><top/><bottom/><diagonal/></border><border><left style="thin"><color rgb="FF90A4AE"/></left><right style="thin"><color rgb="FF90A4AE"/></right><top style="thin"><color rgb="FF90A4AE"/></top><bottom style="thin"><color rgb="FF90A4AE"/></bottom><diagonal/></border></borders><cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs><cellXfs count="6"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/><xf numFmtId="0" fontId="4" fillId="6" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="0" fillId="5" borderId="1" xfId="0" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="3" fillId="3" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="2" fillId="0" borderId="0" xfId="0" applyFont="1"/><xf numFmtId="0" fontId="1" fillId="4" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/></cellXfs></styleSheet>`;
  const sheet=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><cols><col min="1" max="1" width="8" customWidth="1"/><col min="2" max="2" width="22" customWidth="1"/><col min="3" max="3" width="18" customWidth="1"/><col min="4" max="4" width="8" customWidth="1"/><col min="5" max="5" width="11" customWidth="1"/><col min="6" max="6" width="14" customWidth="1"/><col min="7" max="7" width="12" customWidth="1"/><col min="8" max="8" width="55" customWidth="1"/></cols><sheetData>${sd}</sheetData></worksheet>`;
  const zip=buildZip([
    {name:'[Content_Types].xml',data:enc.encode(ct)},
    {name:'_rels/.rels',data:enc.encode(rels)},
    {name:'xl/workbook.xml',data:enc.encode(wb)},
    {name:'xl/_rels/workbook.xml.rels',data:enc.encode(wbr)},
    {name:'xl/styles.xml',data:enc.encode(styles)},
    {name:'xl/worksheets/sheet1.xml',data:enc.encode(sheet)},
  ]);
  const blob=new Blob([zip],{type:'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet'});
  const url=URL.createObjectURL(blob);
  const a=document.createElement('a');
  a.href=url;a.download='program_irigare.xlsx';a.click();
  URL.revokeObjectURL(url);
}

// ══ XLSX IMPORT ══
function parseZipEntry(buffer,fname){
  const view=new DataView(buffer);
  let eocdPos=buffer.byteLength-22;
  for(let i=buffer.byteLength-22;i>=0;i--){
    if(view.getUint32(i,true)===0x06054b50){eocdPos=i;break;}
  }
  if(eocdPos+22>buffer.byteLength)return null;
  const cdOffset=view.getUint32(eocdPos+16,true);
  const cdSize=view.getUint32(eocdPos+12,true);
  const numEntries=view.getUint16(eocdPos+10,true);
  let cdPos=cdOffset;
  const enc=new TextDecoder('utf-8');
  for(let i=0;i<numEntries;i++){
    if(cdPos+46>buffer.byteLength)break;
    const sig=view.getUint32(cdPos,true);
    if(sig!==0x02014b50)break;
    const fnLen=view.getUint16(cdPos+28,true);
    const fnBuf=new Uint8Array(buffer,cdPos+46,fnLen);
    const fn=enc.decode(fnBuf);
    if(fn===fname){
      const lfhOffset=view.getUint32(cdPos+42,true);
      if(lfhOffset+30>buffer.byteLength)return null;
      const lfhSig=view.getUint32(lfhOffset,true);
      if(lfhSig!==0x04034b50)return null;
      const lfhFnLen=view.getUint16(lfhOffset+26,true);
      const lfhExtraLen=view.getUint16(lfhOffset+28,true);
      const compressionMethod=view.getUint16(lfhOffset+8,true);
      const dataOffset=lfhOffset+30+lfhFnLen+lfhExtraLen;
      const dataLen=view.getUint32(lfhOffset+18,true);
      const uncompressedLen=view.getUint32(lfhOffset+22,true);
      if(dataOffset+dataLen>buffer.byteLength)return null;
      console.log("ZIP entry: offset", dataOffset, "length", dataLen, "compressed method", compressionMethod);
      console.log("LFH offset:", lfhOffset, "FnLen:", lfhFnLen, "ExtraLen:", lfhExtraLen);
      const rawDataView=new Uint8Array(buffer,dataOffset,dataLen);
      const rawData=new Uint8Array(rawDataView);  // Make a copy for pako

      // Log first 20 bytes as hex for debugging
      const hexStr = Array.from(rawData.slice(0, 20)).map(b => b.toString(16).padStart(2, '0')).join(' ');
      console.log("First 20 bytes (hex):", hexStr);

      if(compressionMethod===0){
        return rawData;
      } else if(compressionMethod===8){
        console.log("DEFLATE compressed data detected, attempting decompression...");
        try {
          let decompressed;
          if(rawData[0] === 0x78) {
            // Standard zlib-wrapped DEFLATE
            console.log("Standard zlib DEFLATE detected");
            decompressed=pako.inflate(rawData);
          } else {
            // Raw DEFLATE without zlib header (Excel sometimes stores this way)
            console.log("Raw DEFLATE detected (no zlib header), using raw mode...");
            decompressed=pako.inflate(rawData, {raw: true});
          }
          if(!decompressed){
            throw new Error("Decompression returned null/undefined");
          }
          console.log("Decompression successful, size:", decompressed.length);
          return decompressed;
        } catch(e){
          console.error("Decompression failed:", e);
          console.error("Raw data length:", rawData.length, "first bytes:", hexStr);
          showSchedMsg(false,'Eroare: decompresie eșuată - format XLSX nerecunoscut');
          return null;
        }
      }
      console.warn("Unknown compression method:", compressionMethod);
      return rawData;
    }
    cdPos+=46+fnLen+view.getUint16(cdPos+30,true)+view.getUint16(cdPos+32,true);
  }
  return null;
}

function extractXlsxRows(xmlStr, sharedStrings){
  const rows=[];
  console.log("XML first 500 chars:", xmlStr.substring(0, 500));
  const rowRegex=/<row r="(\d+)"[^>]*>(.*?)<\/row>/gs;
  const cellRegex=/<c r="([A-Z]+)(\d+)"[^>]*(?:t="([a-z])")?>(?:<is><t>([^<]*)<\/t><\/is>|<v>([^<]*)<\/v>)?<\/c>/g;
  let rowMatch;
  let rowCount = 0;
  while((rowMatch=rowRegex.exec(xmlStr))!==null){
    rowCount++;
    const rowNum=parseInt(rowMatch[1]);
    const rowData=rowMatch[2];
    const rowObj={num:rowNum};
    let cellMatch;
    while((cellMatch=cellRegex.exec(rowData))!==null){
      const col=cellMatch[1];
      const type=cellMatch[3]; // 's'=string, etc
      const inlineVal=cellMatch[4];  // inline string text
      const val=cellMatch[5]||'';     // numeric value or string index
      let cellVal='';
      if(inlineVal){
        cellVal=inlineVal.trim();
      } else if(type==='s'&&sharedStrings){
        // String index - look up in shared strings
        const idx=parseInt(val);
        cellVal=(sharedStrings[idx]||'').trim();
      } else {
        cellVal=val.trim();
      }
      rowObj[col]=cellVal;
      if(rowNum<=5) console.log("  Cell", col+rowNum, "=", cellVal);
    }
    if(Object.keys(rowObj).length>1){
      rows.push(rowObj);
      console.log("Row "+rowNum+":", rowObj);
    }
  }
  console.log("Total row matches found:", rowCount);
  return rows;
}

function colToNum(col){
  let n=0;
  for(let i=0;i<col.length;i++){
    n=n*26+(col.charCodeAt(i)-64);
  }
  return n;
}

function numToCol(n){
  let col='';
  while(n>0){
    col=String.fromCharCode((n-1)%26+65)+col;
    n=Math.floor((n-1)/26);
  }
  return col;
}

function parseTimeHHMM(s){
  // Handle both text format (HH:MM) and Excel numeric format (0.25 = 6:00)
  const str=String(s).trim();

  // Try parsing as HH:MM format first
  const m=str.match(/^(\d{1,2}):(\d{2})$/);
  if(m){
    const h=parseInt(m[1]),min=parseInt(m[2]);
    if(h>=0&&h<=23&&min>=0&&min<=59){
      const result=h*60+min;
      console.log("Parsed HH:MM time '"+str+"' to minutes:", result);
      return result;
    }
  }

  // Try parsing as decimal (Excel time format)
  const num=parseFloat(str);
  if(!isNaN(num)&&num>=0&&num<=1){
    // Excel stores time as decimal fraction of day (0.0 to 1.0)
    const totalMinutes=num*24*60;
    const minutes=Math.round(totalMinutes)%1440;
    if(minutes<0||minutes>1439)return null;
    console.log("Parsed Excel decimal time '"+str+"' ("+num+") to minutes:", minutes);
    return minutes;
  }

  console.log("Failed to parse time:", str);
  return null;
}

function parseDaysString(s){
  const dayMap={'D':0,'L':1,'M':2,'Mi':3,'J':4,'V':5,'S':6};
  const days=[false,false,false,false,false,false,false];
  if(!s){
    console.log("  parseDaysString: empty input, returning all false");
    return days;
  }
  const str=String(s).trim();
  console.log("  parseDaysString input:", str);
  // Split by spaces or commas
  const parts=str.split(/[\s,]+/);
  for(const p of parts){
    const idx=dayMap[p.trim()];
    if(idx!==undefined){
      days[idx]=true;
      console.log("    Mapped '"+p+"' to index "+idx);
    }
  }
  const daysCount=days.filter(d=>d).length;
  console.log("  parseDaysString result: "+daysCount+" days enabled");
  return days;
}

function importCsvFile(text, fileName){
  try {
    console.log("Starting CSV import, content length:", text.length);

    // Parse CSV - handle quoted values
    function parseCSVLine(line){
      const result=[];
      let current='';
      let inQuotes=false;
      for(let i=0;i<line.length;i++){
        const ch=line[i];
        if(ch==='"'){
          inQuotes=!inQuotes;
        } else if(ch===',' && !inQuotes){
          result.push(current.trim());
          current='';
        } else {
          current+=ch;
        }
      }
      result.push(current.trim());
      return result;
    }

    const lines=text.trim().split('\n');
    console.log("Total lines:", lines.length);

    const rows=[];
    for(let i=0;i<lines.length;i++){
      const parts=parseCSVLine(lines[i]);
      if(parts.length<2)continue;
      const row={};
      row.A=parts[0];  // Releu
      row.B=parts[1];  // Denumire
      row.C=parts[2]||'';  // Zile active
      row.D=parts[3]||'';  // Ciclu #
      row.E=parts[4]||'';  // Ora start
      row.F=parts[5]||'';  // Durată
      rows.push(row);
      if(i<5)console.log("Row", i+":", row);
    }
    console.log("Rows parsed:", rows.length);

    if(rows.length===0){
      showToast('Eroare: nu s-au găsit date în fișier', 'err');
      return;
    }

    // Find header row - look for "Releu" or first data row
    let headerRowIdx=-1;
    for(let i=0;i<rows.length;i++){
      const colA=String(rows[i].A||'').toLowerCase();
      if(colA.includes('releu')){
        console.log("Found header row at", i);
        headerRowIdx=i;
        break;
      }
      const relayNum=parseInt(rows[i].A);
      if(!isNaN(relayNum)&&relayNum>=1&&relayNum<=16){
        console.log("Found first data row at", i);
        headerRowIdx=i-1;
        break;
      }
    }
    if(headerRowIdx<0)headerRowIdx=0;
    console.log("Header row index:", headerRowIdx);

    const relayMap={};
    for(let i=headerRowIdx+1;i<rows.length;i++){
      const row=rows[i];
      const relayNumStr=String(row.A||'').toString().trim();
      console.log("Processing row", i, "A='"+relayNumStr+"'");
      if(!relayNumStr||relayNumStr.includes('PROGRAM')||relayNumStr.includes('SUPRAPUNERI'))continue;

      const relayNum=parseInt(relayNumStr);
      if(isNaN(relayNum)||relayNum<1||relayNum>16){
        console.log("  Skip: invalid relay", relayNum);
        continue;
      }

      const relayIdx=relayNum-1;
      const label=String(row.B||'').toString().trim();
      const daysStr=String(row.C||'').toString().trim();
      const startTimeStr=String(row.E||'').toString().trim();
      const durationStr=String(row.F||'').toString().trim();

      console.log("  R"+relayNum+": label='"+label+"' days='"+daysStr+"' time='"+startTimeStr+"' dur='"+durationStr+"'");

      if(!startTimeStr||!durationStr){
        console.log("    Skip: missing time or duration");
        continue;
      }

      const startMin=parseTimeHHMM(startTimeStr);
      const durationMin=parseInt(durationStr);

      console.log("    Parsed: startMin="+startMin+" durationMin="+durationMin);

      if(startMin===null||isNaN(durationMin)||durationMin<=0){
        console.log("    Skip: invalid values");
        continue;
      }

      if(!relayMap[relayIdx]){
        const relayEntry={id:relayIdx,label:label||'ZONA '+(relayIdx+1),days:parseDaysString(daysStr),cycles:[]};
        relayMap[relayIdx]=relayEntry;
      }
      relayMap[relayIdx].cycles.push({startMin,durationMin});
      console.log("    Added cycle");
    }
    const importedRelayIndices=Object.keys(relayMap).map(k=>parseInt(k));
    const updatedRelays=(cfg.relays||[]).slice();
    for(const idx of importedRelayIndices){
      updatedRelays[idx]=relayMap[idx];
    }
    cfg.relays=updatedRelays;
    buildScheduleCards();
    buildRelayRows(lastRS, lastMO, lastMET);
    markDirty();
    const totalCycles=Object.values(relayMap).reduce((s,r)=>s+(r.cycles||[]).length,0);
    showToast('Importare reușită: '+importedRelayIndices.length+' zone, '+totalCycles+' cicluri', 'ok', 4500);
    const noteText='Import CSV: '+(fileName||'fisier.csv')+' ('+importedRelayIndices.length+' zone, '+totalCycles+' cicluri)';
    apiPost('/api/log/note',{note:noteText}).catch(function(){});
  } catch(e){
    console.error('Import XLSX error:',e);
    showToast('Eroare la importare: '+e.message, 'err');
  }
}

function downloadImportTemplateCSV(){
  const DAY_L=['D','L','M','Mi','J','V','S'];
  function minToHHMM(m){
    const h=Math.floor(m/60),min=m%60;
    return (h<10?'0':'')+h+':'+(min<10?'0':'')+min;
  }
  function daysToStr(days){
    if(!days)return '';
    const arr=[];
    for(let i=0;i<7;i++){
      if(days[i])arr.push(DAY_L[i]);
    }
    return arr.join(' ');
  }

  const lines=['Releu,Denumire,Zile active,Ciclu #,Ora start,Durată (min)'];

  if(cfg.relays && cfg.relays.length>0){
    for(let r=0;r<cfg.relays.length;r++){
      const relay=cfg.relays[r];
      if(!relay)continue;
      const label=relay.label||('ZONA '+(r+1));
      const daysStr=daysToStr(relay.days);
      const cycles=relay.cycles||[];

      if(cycles.length===0){
        // Relay with no cycles - add empty row
        lines.push(`${r+1},"${label}","${daysStr}",1,,`);
      } else {
        // Add a row for each cycle
        for(let c=0;c<cycles.length;c++){
          const cyc=cycles[c];
          const timeStr=minToHHMM(cyc.startMin);
          const dur=cyc.durationMin;
          lines.push(`${r+1},"${label}","${daysStr}",${c+1},"${timeStr}",${dur}`);
        }
      }
    }
  }

  const csv=lines.join('\n');
  const blob=new Blob([csv],{type:'text/csv;charset=utf-8;'});
  const url=URL.createObjectURL(blob);
  const a=document.createElement('a');
  a.href=url;a.download='template_irigare.csv';a.click();
  URL.revokeObjectURL(url);
}

function downloadImportTemplate(){
  const enc=new TextEncoder();
  const COLS=['A','B','C','D','E','F','G','H'];

  // Build shared strings table
  const strings=[];
  const strIdx={};
  function addStr(s){
    if(s===null||s===undefined)return -1;
    const key=String(s);
    if(strIdx[key]!==undefined)return strIdx[key];
    const idx=strings.length;
    strings.push(key);
    strIdx[key]=idx;
    return idx;
  }

  function minToHHMM(m){
    const h=Math.floor(m/60),min=m%60;
    return (h<10?'0':'')+h+':'+(min<10?'0':'')+min;
  }
  function xe(s){
    return (s||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;').replace(/'/g,'&apos;');
  }

  // Helper to create cells with shared string references
  let ri=1,sd='';
  function scStr(ci,val){
    const r=`${COLS[ci]}${ri}`;
    const sIdx=addStr(val);
    return`<c r="${r}" s="2" t="s"><v>${sIdx}</v></c>`;
  }
  function scNum(ci,val){
    const r=`${COLS[ci]}${ri}`;
    return`<c r="${r}" s="2"><v>${val}</v></c>`;
  }
  function row(...cells){const r=`<row r="${ri}">${cells.join('')}</row>\n`;ri++;return r;}
  function emptyRow(){ri++;return`<row r="${ri-1}"/>\n`;}

  // Title
  sd+=`<row r="${ri}"><c r="A${ri}" s="4" t="s"><v>${addStr('TEMPLATE IMPORT — PROGRAM IRIGARE')}</v></c></row>\n`;ri++;
  sd+=emptyRow();

  // Headers
  const hdrs=['Releu','Denumire','Zile active','Ciclu #','Ora start','Durată (min)','Ora sfârșit','Suprapunere cu'];
  hdrs.forEach((h,i)=>addStr(h)); // Pre-add all headers
  sd+=row(...hdrs.map((h,i)=>scStr(i,h)));

  // Examples
  const examples=[
    {id:1,label:'ZONA 1',days:'L Mi V',cycles:[{startMin:360,durationMin:20}]},
    {id:2,label:'ZONA 2',days:'L J V S',cycles:[{startMin:600,durationMin:30}]},
    {id:3,label:'ZONA 3',days:'L J V S',cycles:[{startMin:660,durationMin:20}]}
  ];
  for(const ex of examples){
    const daysStr=ex.days;
    ex.cycles.forEach((c,ci)=>{
      const endM=(c.startMin+c.durationMin)%1440;
      sd+=row(
        scNum(0,ex.id),
        scStr(1,ex.label),
        scStr(2,daysStr),
        scNum(3,ci+1),
        scStr(4,minToHHMM(c.startMin)),
        scNum(5,c.durationMin),
        scStr(6,minToHHMM(endM)),
        scStr(7,'')
      );
    });
  }

  // Build sharedStrings.xml
  const ssXml=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" count="${strings.length}" uniqueCount="${strings.length}">${strings.map(s=>`<si><t>${xe(s)}</t></si>`).join('')}</sst>`;

  const ct=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/><Override PartName="/xl/sharedStrings.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sharedStrings+xml"/></Types>`;
  const rels=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>`;
  const wb=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="Template" sheetId="1" r:id="rId1"/></sheets></workbook>`;
  const wbr=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/><Relationship Id="rId3" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings" Target="sharedStrings.xml"/></Relationships>`;
  const styles=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><fonts count="5"><font><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="13"/><name val="Calibri"/><color rgb="FF1B5E20"/></font><font><sz val="10"/><name val="Calibri"/><color rgb="FFB71C1C"/></font><font><b/><sz val="11"/><name val="Calibri"/><color rgb="FF0D47A1"/></font></fonts><fills count="7"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill><fill><patternFill patternType="solid"><fgColor rgb="FFC8E6C9"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFFFEBEE"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFFFF9C4"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFE8F5E9"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFE3F2FD"/></patternFill></fill></fills><borders count="2"><border><left/><right/><top/><bottom/><diagonal/></border><border><left style="thin"><color rgb="FF90A4AE"/></left><right style="thin"><color rgb="FF90A4AE"/></right><top style="thin"><color rgb="FF90A4AE"/></top><bottom style="thin"><color rgb="FF90A4AE"/></bottom><diagonal/></border></borders><cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs><cellXfs count="6"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/><xf numFmtId="0" fontId="4" fillId="6" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="0" fillId="5" borderId="1" xfId="0" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="3" fillId="3" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/><xf numFmtId="0" fontId="2" fillId="0" borderId="0" xfId="0" applyFont="1"/><xf numFmtId="0" fontId="1" fillId="4" borderId="1" xfId="0" applyFont="1" applyFill="1" applyBorder="1"/></cellXfs></styleSheet>`;
  const sheet=`<?xml version="1.0" encoding="UTF-8" standalone="yes"?><worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><cols><col min="1" max="1" width="8" customWidth="1"/><col min="2" max="2" width="22" customWidth="1"/><col min="3" max="3" width="18" customWidth="1"/><col min="4" max="4" width="8" customWidth="1"/><col min="5" max="5" width="11" customWidth="1"/><col min="6" max="6" width="14" customWidth="1"/><col min="7" max="7" width="12" customWidth="1"/><col min="8" max="8" width="55" customWidth="1"/></cols><sheetData>${sd}</sheetData></worksheet>`;
  const zip=buildZip([
    {name:'[Content_Types].xml',data:enc.encode(ct)},
    {name:'_rels/.rels',data:enc.encode(rels)},
    {name:'xl/workbook.xml',data:enc.encode(wb)},
    {name:'xl/_rels/workbook.xml.rels',data:enc.encode(wbr)},
    {name:'xl/styles.xml',data:enc.encode(styles)},
    {name:'xl/sharedStrings.xml',data:enc.encode(ssXml)},
    {name:'xl/worksheets/sheet1.xml',data:enc.encode(sheet)},
  ]);
  const blob=new Blob([zip],{type:'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet'});
  const url=URL.createObjectURL(blob);
  const a=document.createElement('a');
  a.href=url;a.download='template_irigare.xlsx';a.click();
  URL.revokeObjectURL(url);
}

// ══ WIFI SCAN ══
let wifiSelectedSsid = "", wifiSelectedSecure = false, wifiScanTimer = null;
function rssiToLevelNet(r){ if(r>-55) return 4; if(r>-67) return 3; if(r>-75) return 2; if(r>-85) return 1; return 0; }
function renderWifiNetworks(nets){
  const list = document.getElementById("wifiNetList"); if(!list) return;
  list.style.display = "";
  if(!nets||!nets.length){ list.innerHTML='<div style="padding:10px;font-size:12px;color:var(--text-secondary)">Nu s-au găsit rețele.</div>'; return; }
  nets.sort(function(a,b){return b.rssi-a.rssi;});
  list.innerHTML = "";
  nets.forEach(function(net){
    const lvl = rssiToLevelNet(net.rssi);
    const item = document.createElement("div");
    item.className = "wifi-item" + (net.ssid===wifiSelectedSsid?" selected":"");
    item.innerHTML = `<div class="wifi-bars l${lvl}"><span></span><span></span><span></span><span></span></div>`+
      `<div class="wifi-item-name">${net.ssid.replace(/</g,"&lt;")}</div>`+
      `<div style="font-size:12px;opacity:.6">${net.secure?"🔒":"🔓"}</div>`+
      `<div class="wifi-item-rssi">${net.rssi} dBm</div>`;
    item.addEventListener("click", function(){
      wifiSelectedSsid = net.ssid; wifiSelectedSecure = net.secure;
      list.querySelectorAll(".wifi-item").forEach(function(e){e.classList.remove("selected");});
      item.classList.add("selected");
      const nm = document.getElementById("wifiSelectedName"); if(nm) nm.textContent = net.ssid;
      const pw = document.getElementById("wifiPass");
      if(pw){ pw.placeholder = net.secure?"Parolă WiFi":"Rețea deschisă — parolă opțională"; pw.value=""; pw.focus(); }
      const f = document.getElementById("wifiConnectForm"); if(f) f.style.display="";
      // Pre-completare câmpuri IP static cu valorile existente
      apiGet("/api/net").then(function(r){
        if(!r) return;
        const cb = document.getElementById("wifiStaticEnabled");
        const sf = document.getElementById("wifiStaticFields");
        if(cb){ cb.checked = !!r.staticEnabled; }
        if(sf){ sf.style.display = (!!r.staticEnabled)?"":"none"; }
        const fill = function(id,v){ var el=document.getElementById(id); if(el) el.value=v||""; };
        if(r.staticEnabled && r.ip){
          fill("wifiNetIp",  r.ip);
          fill("wifiNetGw",  r.gateway);
          fill("wifiNetSn",  r.subnet);
          fill("wifiNetDns1",r.dns1);
          fill("wifiNetDns2",r.dns2);
        } else {
          // DHCP activ — pre-completam cu valorile live sau sugestia de static
          fill("wifiNetIp",  r.suggestedIp||r.currentIp||"");
          fill("wifiNetGw",  r.currentGw||"");
          fill("wifiNetSn",  r.currentSn||"255.255.255.0");
          fill("wifiNetDns1",r.currentDns||"8.8.8.8");
          fill("wifiNetDns2","8.8.4.4");
        }
      }).catch(function(){});
    });
    list.appendChild(item);
  });
}
async function doWifiScan(){
  const msg = document.getElementById("wifiScanMsg");
  const btn = document.getElementById("btnWifiScan");
  const list = document.getElementById("wifiNetList");
  if(msg) msg.textContent = "Se scanează...";
  if(btn) btn.disabled = true;
  if(list) list.style.display = "none";
  document.getElementById("wifiConnectForm").style.display = "none";
  wifiSelectedSsid = "";
  try{ await apiGet("/api/wifi/scan"); } catch(_){}
  if(wifiScanTimer) clearInterval(wifiScanTimer);
  let attempts = 0;
  wifiScanTimer = setInterval(async function(){
    attempts++;
    if(attempts>10){ clearInterval(wifiScanTimer); if(msg) msg.textContent="Timeout."; if(btn) btn.disabled=false; return; }
    try{
      const res = await apiGet("/api/wifi/scan");
      if(res && res.status==="done"){
        clearInterval(wifiScanTimer);
        if(msg) msg.textContent = res.networks.length+" rețele găsite.";
        if(btn) btn.disabled = false;
        renderWifiNetworks(res.networks||[]);
      }
    } catch(e){ clearInterval(wifiScanTimer); if(msg) msg.textContent="Eroare."; if(btn) btn.disabled=false; }
  }, 1500);
}
// Shows a full-screen overlay after reboot/net-save and polls the new URL
// every 2s until the device responds, then redirects automatically.
// Initial wait: 8s (ESP32 boot + WiFi association + DHCP/static apply).
function startReconnectPolling(targetUrl, labelHtml){
  // Disable normal refresh loop while waiting
  inFlight = true;

  // Build overlay
  var ov = document.createElement("div");
  ov.id = "reconnectOverlay";
  ov.style.cssText = "position:fixed;inset:0;background:var(--bg0);z-index:99999;"
    + "display:flex;flex-direction:column;align-items:center;justify-content:center;"
    + "gap:20px;padding:32px;text-align:center;";
  ov.innerHTML =
    "<div style='width:64px;height:64px;border-radius:20px;background:var(--green-dim);"
    +   "border:1.5px solid rgba(0,230,118,.4);display:flex;align-items:center;"
    +   "justify-content:center;font-size:30px;box-shadow:0 0 40px rgba(0,230,118,.2)'>💧</div>"
    + "<div style='font-size:22px;font-weight:900;letter-spacing:2px;color:var(--text-primary)'>"
    +   "REPORNIRE...</div>"
    + "<div style='font-size:13px;color:var(--text-secondary);max-width:280px;line-height:1.6'>"
    +   labelHtml + "</div>"
    + "<div id='rcSpinWrap' style='position:relative;width:56px;height:56px'>"
    +   "<svg viewBox='0 0 56 56' style='width:56px;height:56px;animation:spin 1.2s linear infinite'>"
    +   "<circle cx='28' cy='28' r='24' fill='none' stroke='var(--border)' stroke-width='4'/>"
    +   "<circle cx='28' cy='28' r='24' fill='none' stroke='var(--green)' stroke-width='4'"
    +   " stroke-dasharray='40 110' stroke-linecap='round'/></svg>"
    + "</div>"
    + "<div id='rcStatus' style='font-size:12px;font-family:monospace;color:var(--text-secondary)'>"
    +   "Se așteaptă repornirea dispozitivului...</div>"
    + "<div id='rcCountdown' style='font-size:13px;color:var(--text-dim)'></div>";
  document.body.appendChild(ov);

  var rcStatus   = document.getElementById("rcStatus");
  var rcCountdown= document.getElementById("rcCountdown");
  var attempts   = 0;
  var maxAttempts= 30;   // 30 × 2s = 60s total timeout
  var initialWait= 8000; // wait 8s before first probe (ESP32 boot time)
  var pollInterval = 2000;
  var pollTimer  = null;
  var done       = false;

  function setStatus(txt, color){
    if(rcStatus) rcStatus.textContent = txt;
    if(rcStatus && color) rcStatus.style.color = color;
  }
  function setCountdown(txt){
    if(rcCountdown) rcCountdown.textContent = txt;
  }

  // Countdown display during initial wait
  var waitLeft = Math.round(initialWait / 1000);
  setCountdown("Pornire în " + waitLeft + "s...");
  var cdTimer = setInterval(function(){
    waitLeft--;
    if(waitLeft > 0) setCountdown("Pornire în " + waitLeft + "s...");
    else { clearInterval(cdTimer); setCountdown(""); }
  }, 1000);

  function probe(){
    if(done) return;
    attempts++;
    setStatus("Încearcă reconectarea... (" + attempts + "/" + maxAttempts + ")", "var(--text-secondary)");
    fetch(targetUrl + "api/status", {
      cache: "no-store",
      headers: { "Authorization": getAuthHeader() },
      signal: AbortSignal.timeout ? AbortSignal.timeout(3000) : undefined
    })
    .then(function(resp){
      if(resp.status === 200 || resp.status === 401){
        done = true;
        clearInterval(pollTimer);
        setStatus("✓ Dispozitiv online! Se redirecționează...", "var(--green)");
        setCountdown("");
        setTimeout(function(){ window.location.href = targetUrl; }, 800);
      }
    })
    .catch(function(){
      // still booting — keep polling
      if(attempts >= maxAttempts){
        done = true;
        clearInterval(pollTimer);
        setStatus("Timeout. Deschide manual: " + targetUrl, "var(--amber)");
        setCountdown("");
        // add manual link
        var link = document.createElement("a");
        link.href = targetUrl; link.textContent = targetUrl;
        link.style.cssText = "color:var(--green);font-family:monospace;font-size:13px;margin-top:8px";
        ov.appendChild(link);
      }
    });
  }

  // First probe after initial wait
  setTimeout(function(){
    probe();
    pollTimer = setInterval(probe, pollInterval);
  }, initialWait);
}

async function doWifiConnect(){
  const msg = document.getElementById("wifiConnectMsg");
  const btn = document.getElementById("btnWifiConnect");
  const pw = document.getElementById("wifiPass");
  if(!wifiSelectedSsid){ if(msg) msg.textContent="Selectează o rețea."; return; }
  // Colectăm parametrii IP static dacă e activat
  const useStatic = document.getElementById("wifiStaticEnabled")?.checked || false;
  const wip  = (document.getElementById("wifiNetIp")||{}).value||"";
  const wgw  = (document.getElementById("wifiNetGw")||{}).value||"";
  const wsn  = (document.getElementById("wifiNetSn")||{}).value||"255.255.255.0";
  const wd1  = (document.getElementById("wifiNetDns1")||{}).value||"8.8.8.8";
  const wd2  = (document.getElementById("wifiNetDns2")||{}).value||"8.8.4.4";
  if(useStatic && (!wip||!wgw)){ if(msg){ msg.textContent="Completează IP și Gateway pentru IP static."; msg.style.color="var(--red)"; } return; }
  if(msg) msg.textContent = "Se conectează...";
  if(btn) btn.disabled = true;
  try{
    const payload = {ssid:wifiSelectedSsid, password:pw?pw.value:"",
      staticEnabled:useStatic, ip:wip, gateway:wgw, subnet:wsn, dns1:wd1, dns2:wd2};
    const res = await apiPost("/api/wifi/connect", payload);
    if(res&&res.ok){
      const target = (useStatic&&wip) ? "http://"+wip+"/" : window.location.origin+"/";
      const lbl = useStatic
        ? "Rețea: <strong style='color:var(--text-primary)'>"+wifiSelectedSsid+"</strong><br>"
          +"IP static: <strong style='color:var(--green);font-family:monospace'>"+wip+"</strong><br>"
          +"Dispozitivul repornește și se reconectează la noul IP."
        : "Rețea: <strong style='color:var(--text-primary)'>"+wifiSelectedSsid+"</strong><br>"
          +"DHCP activ. IP va fi alocat automat.";
      startReconnectPolling(target.endsWith("/")?target:target+"/", lbl);
    } else {
      if(msg) msg.textContent = "❌ " + (res?res.err:"eroare");
      if(btn) btn.disabled = false;
    }
  } catch(e){
    if(msg) msg.textContent = "❌ " + (e&&e.message||"eroare");
    if(btn) btn.disabled = false;
  }
}

// ══ NET CONFIG ══
async function loadNetConfig(updateCb){
  try{
    const r = await apiGet("/api/net");
    const cb = document.getElementById("netStaticEnabled");
    const f  = document.getElementById("netStaticFields");
    if(updateCb !== false){ if(cb){ cb.checked = !!r.staticEnabled; } if(f){ f.style.display = (!!r.staticEnabled)?"":"none"; } }
    const visible = cb && cb.checked;
    if(!visible) return;
    const setv = function(id,v){ const el=document.getElementById(id); if(el&&!el.value) el.value=v||""; };
    const setf = function(id,v){ const el=document.getElementById(id); if(el) el.value=v||""; };
    if(r.staticEnabled && r.ip){ setf("netIp",r.ip); setf("netGw",r.gateway); setf("netSn",r.subnet); setf("netDns1",r.dns1); setf("netDns2",r.dns2); }
    else { setv("netIp",r.suggestedIp||""); setv("netGw",r.currentGw||""); setv("netSn",r.currentSn||"255.255.255.0"); setv("netDns1",r.currentDns||"8.8.8.8"); setv("netDns2","8.8.4.4"); }
    const cur = document.getElementById("netCurrentIp"); if(cur) cur.textContent = r.currentIp||"-";
    const hint = document.getElementById("netDhcpHint");
    if(hint && r.currentIp){ hint.textContent = "IP DHCP curent: "+r.currentIp+(r.suggestedIp?" · Sugerat static: "+r.suggestedIp:""); hint.style.display=""; }
  } catch(_){}
}

// ══ MAIN REFRESH LOOP ══
async function refresh(){
  if(sessionStorage.getItem("loggedOut")==="1"){ showLoginModal("Autentificare necesară."); return; }
  if(inFlight) return;
  inFlight = true;
  try{
    const st = await apiGet("/api/status");
    lastOkMs = Date.now();

    // RTC
    lastRtc = st.rtc||"";
    const d = document.getElementById("rtcDate"); if(d) d.textContent = fmtDate(st.rtc);
    const t = document.getElementById("rtcTime"); if(t) t.textContent = fmtTime(st.rtc);

    // Network
    const wi = document.getElementById("ipAddr"); if(wi) wi.textContent = st.wifi||"-";
    const ib = document.getElementById("inetBadge");
    if(ib){
      if(st.internet){ ib.innerHTML='<span class="dot" style="background:var(--green);box-shadow:0 0 4px rgba(0,230,118,.6)"></span>INTERNET OK'; ib.style.background="rgba(0,230,118,.08)"; ib.style.borderColor="rgba(0,230,118,.3)"; ib.style.color="var(--green)"; }
      else { ib.innerHTML='<span class="dot" style="background:var(--red)"></span>NO INTERNET'; ib.style.background="rgba(255,23,68,.06)"; ib.style.borderColor="rgba(255,23,68,.25)"; ib.style.color="var(--red)"; }
    }
    const itb = document.getElementById("ipTypeBadge");
    if(itb){
      if(st.staticIp){ itb.innerHTML='<span class="dot" style="background:var(--amber)"></span>STATIC'; itb.style.background="rgba(255,171,0,.08)"; itb.style.borderColor="rgba(255,171,0,.35)"; itb.style.color="var(--amber)"; }
      else { itb.innerHTML='<span class="dot" style="background:var(--blue);box-shadow:0 0 4px rgba(0,176,255,.5)"></span>DHCP'; itb.style.background="rgba(0,176,255,.06)"; itb.style.borderColor="rgba(0,176,255,.3)"; itb.style.color="var(--blue)"; }
    }
    updateWifiMeter(st.rssi, st.ssid);

    // BME280
    const bme = st.bme||{};
    const tv = document.getElementById("tempVal"); if(tv){ tv.textContent = bme.ok&&bme.tempC!=null ? Number(bme.tempC).toFixed(1) : "-"; tv.style.color = tempColor(bme.tempC); }
    const hv = document.getElementById("humVal");  if(hv)  hv.textContent = bme.ok&&bme.humPct!=null  ? Number(bme.humPct).toFixed(0)  : "-";
    const pv = document.getElementById("presVal"); if(pv)  pv.textContent = bme.ok&&bme.pressHpa!=null? Number(bme.pressHpa).toFixed(0): "-";

    // Soil
    const soil = st.soil||{};
    const sp = document.getElementById("soilPct");
    const sr = document.getElementById("soilRaw");
    const sb2= document.getElementById("soilBar");
    const sl = document.getElementById("soilLabel");
    if(soil.ok && soil.pct!=null){
      const pct = Math.round(Number(soil.pct)*10)/10;
      const sc  = soilColor(pct);
      if(sp){ sp.textContent = pct.toFixed(1); sp.style.color = sc; }
      if(sr) sr.textContent = "(raw "+soil.raw+")";
      if(sb2){ sb2.style.width=Math.min(100,pct)+"%"; sb2.style.background=sc; sb2.style.color=sc; }
      if(sl){ sl.textContent = soilLabel(pct); sl.style.color = sc; }
    } else {
      if(sp) sp.textContent="-"; if(sr) sr.textContent=""; if(sb2) sb2.style.width="0%"; if(sl) sl.textContent="–";
    }

    // Config (once)
    if(!cfg){ cfg = await apiGet("/api/config"); buildScheduleCards(); }
    updateNextIrrPanel(lastRtc);

    // Relay states
    const relayCount = (cfg&&cfg.relays) ? cfg.relays.length : (Array.isArray(st.relayStates)?st.relayStates.length:0);
    const rs = Array.isArray(st.relayStates) ? st.relayStates.slice(0,relayCount) : Array(relayCount).fill(false);
    const mo = Array.isArray(st.manualOverride) ? st.manualOverride.slice(0,relayCount) : Array(relayCount).fill(false);
    const met = Array.isArray(st.manualRemSec) ? st.manualRemSec.slice(0,relayCount) : Array(relayCount).fill(0);
    lastRS = rs; lastMO = mo; lastMET = met;
    buildRelayDots(rs, mo);
    buildRelayRows(rs, mo, met);

    // Global mode badge
    const anyManual = mo.some(Boolean);
    const mb = document.getElementById("modeBadge");
    if(mb){
      if(anyManual){ mb.innerHTML='<span class="dot" style="background:var(--amber)"></span>MANUAL ACTIV'; mb.style.background="rgba(255,171,0,.1)"; mb.style.borderColor="rgba(255,171,0,.4)"; mb.style.color="var(--amber)"; }
      else { mb.innerHTML='<span class="dot" style="background:var(--green);box-shadow:0 0 4px rgba(0,230,118,.6)"></span>AUTO'; mb.style.background="rgba(0,230,118,.1)"; mb.style.borderColor="rgba(0,230,118,.4)"; mb.style.color="var(--green)"; }
    }

    // Update time — folosim ora RTC de pe server, nu ora browserului
    const ut = document.getElementById("updateTime");
    if(ut) ut.textContent = fmtTime(st.rtc);

  } catch(e){
    if(e&&e.httpStatus===401){ showLoginModal("Autentificare necesară."); }
    else { console.error(e); }
  } finally {
    inFlight = false;
  }
}

// ══ RELAY LOG ══
var logAllEntries = [];
var logActiveFilter = "all"; // "all" or a src-label string

function getLogEntryTag(e){
  if(e.note){
    if(e.src==="boot")    return "BOOT";
    if(e.src==="wifi")    return "WIFI";
    if(e.src==="ota")     return "OTA";
    if(e.src==="offline") return "DOWN";
    return "NOTE";
  }
  return (e.src||"").toUpperCase();
}

async function loadLog(){
  const list = document.getElementById("logList");
  const cnt  = document.getElementById("logCount");
  try{
    const data = await apiGet("/api/log");
    logAllEntries = data || [];
    buildLogFilter();
    applyLogFilter();
    if(cnt) cnt.textContent = logAllEntries.length ? logAllEntries.length+" înreg." : "";
  } catch(e){
    if(list) list.innerHTML='<div class="log-empty">Eroare la încărcare</div>';
  }
}

function buildLogFilter(){
  const bar = document.getElementById("logFilterBar"); if(!bar) return;
  if(!logAllEntries.length){ bar.style.display="none"; return; }
  const usedTags = new Set();
  logAllEntries.forEach(function(e){ usedTags.add(getLogEntryTag(e)); });
  if(usedTags.size <= 1){ bar.style.display="none"; return; }
  bar.style.display = "flex";
  if(logActiveFilter !== "all" && !usedTags.has(logActiveFilter))
    logActiveFilter = "all";
  // Tag display order
  const ORDER = ["MANUAL","AUTO","SCHEDULE","TIMER","BOOT","WIFI","OTA","DOWN","NOTE"];
  const sorted = ORDER.filter(function(t){ return usedTags.has(t); });
  usedTags.forEach(function(t){ if(!ORDER.includes(t)) sorted.push(t); });
  var chips = '<span class="log-chip'+(logActiveFilter==="all"?" active":"")
            + '" onclick="setLogFilter(\'all\')">Toate</span>';
  sorted.forEach(function(tag){
    const active = (logActiveFilter === tag) ? " active" : "";
    const safe = tag.replace(/'/g,"\\'");
    chips += '<span class="log-chip'+active+'" onclick="setLogFilter(\''+safe+'\')">'+tag+'</span>';
  });
  bar.innerHTML = chips;
}

function setLogFilter(f){
  logActiveFilter = f;
  buildLogFilter();
  applyLogFilter();
}

function applyLogFilter(){
  var filtered = logActiveFilter === "all"
    ? logAllEntries
    : logAllEntries.filter(function(e){ return getLogEntryTag(e) === logActiveFilter; });
  renderLog(filtered);
}
function renderLog(entries){
  const list = document.getElementById("logList"); if(!list) return;
  if(!entries||!entries.length){
    list.innerHTML='<div class="log-empty">Nicio înregistrare</div>';
    return;
  }
  let html = "";
  entries.forEach(function(e){
    if(e.note){
      const safeNote = (e.note||"").replace(/</g,"&lt;");
      var badgeStyle, textColor, srcLabel;
      if(e.src==="boot"){
        badgeStyle="background:rgba(0,188,212,.15);color:#00bcd4;border-color:rgba(0,188,212,.3)";
        textColor="#00bcd4"; srcLabel="BOOT";
      } else if(e.src==="wifi"){
        badgeStyle="background:rgba(33,150,243,.15);color:#2196f3;border-color:rgba(33,150,243,.3)";
        textColor="#2196f3"; srcLabel="WIFI";
      } else if(e.src==="ota"){
        badgeStyle="background:rgba(156,39,176,.15);color:#ce93d8;border-color:rgba(156,39,176,.3)";
        textColor="#ce93d8"; srcLabel="OTA";
      } else if(e.src==="offline"){
        badgeStyle="background:rgba(255,23,68,.15);color:var(--red);border-color:rgba(255,23,68,.3)";
        textColor="var(--red)"; srcLabel="DOWN";
      } else {
        badgeStyle="background:rgba(255,171,0,.15);color:var(--amber);border-color:rgba(255,171,0,.3)";
        textColor="var(--amber)"; srcLabel="NOTE";
      }
      html += '<div class="log-entry note">'
            + '<span class="log-ts">'+e.ts+'</span>'
            + '<span class="log-relay" style="flex:1;color:'+textColor+'">'+safeNote+'</span>'
            + '<span class="log-src" style="'+badgeStyle+'">'+srcLabel+'</span>'
            + '</div>';
      return;
    }
    const label = (cfg&&cfg.relays&&cfg.relays[e.id]&&cfg.relays[e.id].label)
                  ? cfg.relays[e.id].label : "ZONA "+(e.id+1);
    const stateText = e.on ? "ON" : "OFF";
    const cls = e.on ? "on" : "off";
    const safeLbl = label.replace(/</g,"&lt;");
    html += '<div class="log-entry '+cls+'">'
          + '<span class="log-ts">'+e.ts+'</span>'
          + '<span class="log-relay">R'+(e.id+1)+' '+safeLbl+'</span>'
          + '<span class="log-state">'+stateText+'</span>'
          + '<span class="log-src '+e.src+'">'+e.src.toUpperCase()+'</span>'
          + '</div>';
  });
  list.innerHTML = html;
}
async function clearLog(){
  if(!confirm("Confirmi ștergerea jurnalului de stări relee?\nAceastă operație este ireversibilă.")) return;
  const msg = document.getElementById("logMsg");
  try{
    const r = await fetch("/api/log", {method:"DELETE", headers:{"Authorization":getAuthHeader()}});
    if(r.status===401){ showLoginModal("Autentificare necesară."); return; }
    if(msg){ msg.textContent="✓ Jurnal șters"; msg.style.color="var(--green)"; setTimeout(function(){ msg.textContent=""; },2000); }
    logAllEntries = [];
    logActiveFilter = "all";
    const bar = document.getElementById("logFilterBar"); if(bar) bar.style.display="none";
    renderLog([]);
    const cnt = document.getElementById("logCount"); if(cnt) cnt.textContent="";
  } catch(e){
    if(msg){ msg.textContent="Eroare"; msg.style.color="var(--red)"; }
  }
}

// ══ INIT ══
window.addEventListener("load", function(){
  // Tabs
  document.querySelectorAll(".tab-btn").forEach(function(btn){
    btn.addEventListener("click", function(){
      const tab = btn.getAttribute("data-tab");
      document.querySelectorAll(".tab-btn").forEach(b=>b.classList.remove("active"));
      document.querySelectorAll(".tab-content").forEach(c=>c.classList.remove("active"));
      btn.classList.add("active");
      const tc = document.getElementById("tab-"+tab); if(tc) tc.classList.add("active");
      // Show/hide save bar only if there are unsaved changes
      const sb = document.getElementById("savebar");
      if(sb) sb.style.display = (tab==="schedule" && schedDirty) ? "block" : "none";
      // Load log when switching to log tab
      if(tab==="log") loadLog();
    });
  });

  // Login
  document.getElementById("loginBtn").addEventListener("click", tryLogin);
  document.getElementById("loginPass").addEventListener("keydown", function(e){ if(e.key==="Enter") tryLogin(); });
  document.getElementById("btnLogout").addEventListener("click", doLogout);

  // OTA modal
  function openOtaModal(){
    document.getElementById("otaFwFile").value="";
    document.getElementById("otaFileLabel").textContent="Selectează fișier .bin";
    document.getElementById("otaFileArea").style.borderColor="";
    document.getElementById("otaUploadBtn").disabled=true;
    document.getElementById("otaProgressWrap").style.display="none";
    document.getElementById("otaProgressBar").style.width="0%";
    document.getElementById("otaStatusMsg").textContent="";
    document.getElementById("otaStatusMsg").style.color="var(--text-secondary)";
    document.getElementById("otaModal").classList.add("open");
  }
  function closeOtaModal(){
    document.getElementById("otaModal").classList.remove("open");
  }
  document.getElementById("btnOTA").addEventListener("click", openOtaModal);
  document.getElementById("btnCloseOTA").addEventListener("click", closeOtaModal);
  document.getElementById("btnCancelOTA").addEventListener("click", closeOtaModal);
  document.getElementById("otaModal").addEventListener("click", function(e){ if(e.target===this) closeOtaModal(); });
  document.getElementById("otaFwFile").addEventListener("change", function(){
    const f = this.files[0];
    if(f){
      document.getElementById("otaFileLabel").textContent = f.name+" ("+Math.round(f.size/1024)+" KB)";
      document.getElementById("otaFileArea").style.borderColor="rgba(0,230,118,.6)";
      document.getElementById("otaUploadBtn").disabled=false;
    } else {
      document.getElementById("otaFileLabel").textContent="Selectează fișier .bin";
      document.getElementById("otaFileArea").style.borderColor="";
      document.getElementById("otaUploadBtn").disabled=true;
    }
  });
  document.getElementById("otaUploadBtn").addEventListener("click", function(){
    const fwFile = document.getElementById("otaFwFile");
    if(!fwFile.files.length) return;
    const statusEl = document.getElementById("otaStatusMsg");
    const progWrap = document.getElementById("otaProgressWrap");
    const progBar  = document.getElementById("otaProgressBar");
    const btn      = document.getElementById("otaUploadBtn");
    btn.disabled=true;
    progWrap.style.display="";
    progBar.style.width="0%";
    statusEl.textContent="Se trimite..."; statusEl.style.color="var(--text-secondary)";
    const form = new FormData();
    form.append("update", fwFile.files[0]);
    const xhr = new XMLHttpRequest();
    xhr.open("POST", "/update", true);
    xhr.setRequestHeader("Authorization", getAuthHeader());
    xhr.upload.onprogress = function(e){
      if(e.lengthComputable){
        const p = Math.round(e.loaded/e.total*100);
        progBar.style.width=p+"%";
        statusEl.textContent = p<100 ? "Upload: "+p+"%" : "Se scrie în flash...";
      }
    };
    xhr.onload = function(){
      if(xhr.status===200){
        progBar.style.width="100%";
        statusEl.textContent="✓ Upload reușit. Repornire în 4s..."; statusEl.style.color="var(--green)";
        setTimeout(function(){ window.location.reload(); }, 4000);
      } else {
        statusEl.textContent="Eroare: "+xhr.responseText; statusEl.style.color="var(--red)";
        btn.disabled=false;
      }
    };
    xhr.onerror=function(){ statusEl.textContent="Eroare rețea la upload."; statusEl.style.color="var(--red)"; btn.disabled=false; };
    xhr.send(form);
  });

  // All-off button
  document.getElementById("btnAllOff").addEventListener("click", doAllOff);

  // Timer preset buttons
  document.querySelectorAll(".timer-preset-btn").forEach(function(btn){
    btn.addEventListener("click", function(){
      const min = parseInt(btn.getAttribute("data-min"));
      document.querySelectorAll(".timer-preset-btn").forEach(function(b){ b.classList.remove("sel"); });
      btn.classList.add("sel");
      const dr = document.getElementById("mtDurRow");
      if(min === 0){
        if(dr){ dr.style.display="flex"; }
      } else {
        mtDurMin = min;
        const dv = document.getElementById("mtDurVal"); if(dv) dv.textContent = mtDurMin;
        if(dr){ dr.style.display="none"; }
      }
    });
  });

  // Manual timer modal
  document.getElementById("mtOk").addEventListener("click", function(){ startManualWithTimer(true); });
  document.getElementById("mtNoTimer").addEventListener("click", function(){ startManualWithTimer(false); });
  document.getElementById("mtCancel").addEventListener("click", closeMtModal);
  document.getElementById("mtModal").addEventListener("click", function(e){ if(e.target===this) closeMtModal(); });
  document.getElementById("mtMinus").addEventListener("click", function(){ updateMtDur(-MT_STEP); });
  document.getElementById("mtPlus").addEventListener("click", function(){ updateMtDur(+MT_STEP); });

  // Time picker modal
  document.getElementById("tpOk").addEventListener("click", confirmTimePicker);
  document.getElementById("tpCancel").addEventListener("click", closeTimePicker);
  document.getElementById("tpModal").addEventListener("click", function(e){ if(e.target===this) closeTimePicker(); });
  document.getElementById("tpInput").addEventListener("keydown", function(e){ if(e.key==="Enter") confirmTimePicker(); else if(e.key==="Escape") closeTimePicker(); });

  // Cycles modal
  document.getElementById("cyclesCloseBtn").addEventListener("click", closeCyclesModal);
  document.getElementById("cyclesDoneBtn").addEventListener("click", closeCyclesModal);
  document.getElementById("cyclesModal").addEventListener("click", function(e){ if(e.target===this) closeCyclesModal(); });
  document.getElementById("addCycleBtn").addEventListener("click", addCycleToModal);

  // Overlap warning modal
  document.getElementById("overlapOkBtn").addEventListener("click", closeOverlapWarning);
  document.getElementById("overlapModal").addEventListener("click", function(e){ if(e.target===this) closeOverlapWarning(); });

  // Save schedule
  document.getElementById("btnSave").addEventListener("click", saveAll);
  // Export XLSX
  document.getElementById("btnExportXlsx").addEventListener("click", downloadScheduleXLSX);
  // Import XLSX
  document.getElementById("btnImportCsv").addEventListener("click", function(){
    document.getElementById("csvImportInput").click();
  });
  document.getElementById("csvImportInput").addEventListener("change", function(){
    const file = this.files[0];
    if(!file) { console.log("No file selected"); return; }
    console.log("Selected CSV file:", file.name, file.size, "bytes");
    const reader = new FileReader();
    reader.onerror = function(e) {
      console.error("FileReader error:", e);
      showSchedMsg(false,'Eroare la citire fișier');
    };
    reader.onload = function(e) {
      try {
        console.log("CSV file loaded");
        importCsvFile(e.target.result, file.name);
      } catch(err) {
        console.error("Import error:", err);
        showSchedMsg(false,'Eroare: '+err.message);
      }
    };
    reader.readAsText(file);
    this.value = '';
  });
  // Download CSV template
  document.getElementById("btnTemplateCsv").addEventListener("click", downloadImportTemplateCSV);

  // WiFi scan & connect
  document.getElementById("btnWifiScan").addEventListener("click", doWifiScan);
  document.getElementById("btnWifiConnect").addEventListener("click", doWifiConnect);
  document.getElementById("btnWifiCancel").addEventListener("click", function(){
    document.getElementById("wifiConnectForm").style.display = "none";
    document.getElementById("wifiNetList").querySelectorAll(".wifi-item").forEach(e=>e.classList.remove("selected"));
    wifiSelectedSsid = "";
    document.getElementById("wifiConnectMsg").textContent = "";
  });

  // Change password modal — open / close
  function openChangePassModal(){
    document.getElementById("pwdCur").value="";
    document.getElementById("pwdNew").value="";
    document.getElementById("pwdNew2").value="";
    const msg=document.getElementById("pwdMsg");
    msg.textContent=""; msg.style.color="var(--text-secondary)";
    document.getElementById("changePassModal").classList.add("open");
    setTimeout(()=>document.getElementById("pwdCur").focus(),80);
  }
  function closeChangePassModal(){
    document.getElementById("changePassModal").classList.remove("open");
  }
  document.getElementById("btnOpenChangePass").addEventListener("click", openChangePassModal);
  document.getElementById("btnCloseChangePass").addEventListener("click", closeChangePassModal);
  document.getElementById("btnCancelChangePass").addEventListener("click", closeChangePassModal);
  document.getElementById("changePassModal").addEventListener("click", function(e){
    if(e.target===this) closeChangePassModal();
  });

  // Change password — save
  document.getElementById("btnChangePwd").addEventListener("click", async function(){
    const msg = document.getElementById("pwdMsg");
    const cur = (document.getElementById("pwdCur")||{}).value||"";
    const np  = (document.getElementById("pwdNew")||{}).value||"";
    const np2 = (document.getElementById("pwdNew2")||{}).value||"";
    msg.textContent = ""; msg.style.color = "var(--text-secondary)";
    if(!cur||!np){ msg.textContent = "Completează parola curentă și parola nouă."; msg.style.color="var(--red)"; return; }
    if(np.length<4){ msg.textContent = "Parola nouă trebuie să aibă minim 4 caractere."; msg.style.color="var(--red)"; return; }
    if(np!==np2){ msg.textContent = "Confirmarea parolei nu se potrivește."; msg.style.color="var(--red)"; return; }
    try{
      msg.textContent = "Se salvează...";
      await apiPost("/api/auth/password", {current:cur,new:np,confirm:np2});
      const u = sessionStorage.getItem("auth_user")||AUTH_DEFAULT_USER;
      setAuth(u, np);
      msg.textContent = "✓ Parola a fost schimbată."; msg.style.color="var(--green)";
      setTimeout(closeChangePassModal, 1200);
    } catch(e){
      msg.textContent = (e&&e.message)||"Eroare la schimbarea parolei."; msg.style.color="var(--red)";
      if(e&&e.httpStatus===401) showLoginModal("Sesiune expirată.");
    }
  });

  // Net static toggle
  const netCb = document.getElementById("netStaticEnabled");
  if(netCb) netCb.addEventListener("change", function(){
    const f = document.getElementById("netStaticFields");
    if(f) f.style.display = netCb.checked?"":"none";
    if(netCb.checked) loadNetConfig(false);
  });

  // WiFi connect form — toggle IP static
  const wifiStCb = document.getElementById("wifiStaticEnabled");
  if(wifiStCb) wifiStCb.addEventListener("change", function(){
    const sf = document.getElementById("wifiStaticFields");
    if(sf) sf.style.display = wifiStCb.checked?"":"none";
  });

  // ── Reconnect overlay with polling ──────────────────────────────────────
  // startReconnectPolling este definita in scope global (vezi mai sus).

  // Save net config
  document.getElementById("btnSaveNet").addEventListener("click", async function(){
    const msg = document.getElementById("netMsg");
    const en  = document.getElementById("netStaticEnabled").checked;
    const ip  = (document.getElementById("netIp")||{}).value||"";
    const gw  = (document.getElementById("netGw")||{}).value||"";
    const sn  = (document.getElementById("netSn")||{}).value||"255.255.255.0";
    const d1  = (document.getElementById("netDns1")||{}).value||"8.8.8.8";
    const d2  = (document.getElementById("netDns2")||{}).value||"8.8.4.4";
    if(en&&(!ip||!gw)){ msg.textContent="Completează IP și Gateway."; msg.style.color="var(--red)"; return; }
    try{
      msg.textContent = "Se salvează..."; msg.style.color="var(--text-secondary)";
      const r = await apiPost("/api/net",{staticEnabled:en,ip,gateway:gw,subnet:sn,dns1:d1,dns2:d2});
      if(r.ok){
        const target = (en&&ip) ? "http://"+ip+"/" : window.location.origin+"/";
        const lbl = en
          ? "IP static configurat: <strong style='color:var(--green);font-family:monospace'>"
            + ip + "</strong><br>Dispozitivul repornește și se reconectează la noul IP."
          : "DHCP activat. Dispozitivul repornește și obține IP automat.";
        startReconnectPolling(target.endsWith("/") ? target : target+"/", lbl);
      } else { msg.textContent = "❌ "+(r.err||"eroare"); msg.style.color="var(--red)"; }
    } catch(e){ msg.textContent = "❌ "+((e&&e.message)||"eroare"); msg.style.color="var(--red)"; }
  });

  // Log tab buttons
  document.getElementById("btnLogRefresh").addEventListener("click", loadLog);
  document.getElementById("btnLogClear").addEventListener("click", clearLog);

  // Reboot
  document.getElementById("btnRebootNet").addEventListener("click", async function(){
    const msg = document.getElementById("netMsg");
    try{ await apiPost("/api/reboot",{}); } catch(_){}
    const target = window.location.origin + "/";
    startReconnectPolling(target, "Repornire inițiată. Se reconectează automat...");
  });

  // Check session
  if(!sessionStorage.getItem("auth_user")||!sessionStorage.getItem("auth_pass")){
    sessionStorage.setItem("loggedOut","1");
  }

  // Watchdog
  setInterval(function(){
    const age = lastOkMs ? (Date.now()-lastOkMs)/1000 : 999;
    updateLiveBadge(age<6, age);
  }, 1000);

  loadNetConfig();
  refresh();
  setInterval(refresh, 2000);
});
</script>
<div id="toastContainer"></div>
</body>
</html>

)HTML";

const char OTA_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>IRIGARE WEMOS — OTA</title>
<style>
:root{
  --bg0:#0A0E13;--bg1:#111820;--bg2:#182030;--bg3:#1E2A3A;
  --green:#00E676;--green-dark:#00C853;--green-dim:#1A3D2B;
  --red:#FF1744;--red-dim:#3D0A12;
  --amber:#FFAB00;
  --blue:#00B0FF;
  --text-primary:#E8F0E9;--text-secondary:#7A9080;--text-dim:#3D5040;
  --border:#1E3028;--border-bright:#2A4A38;--radius:14px;
}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,'Segoe UI',system-ui,sans-serif;background:var(--bg0);color:var(--text-primary);min-height:100vh;}
a{color:var(--green);text-decoration:none}
.appbar{position:sticky;top:0;z-index:100;background:var(--bg1);border-bottom:1px solid var(--border);display:flex;align-items:center;gap:12px;padding:10px 16px;}
.appbar-logo{width:32px;height:32px;border-radius:8px;display:flex;align-items:center;justify-content:center;background:var(--green-dim);border:1px solid rgba(0,230,118,.3);font-size:16px;}
.appbar-title{font-size:18px;font-weight:900;letter-spacing:3px;color:var(--text-primary);flex:1;}
.back-btn{padding:6px 12px;border-radius:8px;border:1px solid var(--border);background:var(--bg2);color:var(--text-secondary);font-size:12px;font-weight:700;cursor:pointer;text-decoration:none;display:inline-flex;align-items:center;gap:6px;}
.back-btn:hover{background:var(--bg3);color:var(--text-primary);}
.main{max-width:520px;margin:0 auto;padding:20px 16px;}
.panel{background:var(--bg1);border:1px solid var(--border);border-radius:var(--radius);padding:20px;}
.panel+.panel{margin-top:12px;}
.section-label{font-size:11px;font-weight:700;letter-spacing:1.8px;color:var(--text-secondary);text-transform:uppercase;display:flex;align-items:center;gap:6px;margin-bottom:14px;}
.file-area{width:100%;padding:14px;background:var(--bg2);border:1.5px dashed var(--border-bright);border-radius:10px;color:var(--text-secondary);font-size:13px;cursor:pointer;text-align:center;transition:border-color .15s,background .15s;}
.file-area:hover{border-color:rgba(0,230,118,.4);background:var(--green-dim);}
input[type=file]{display:none;}
.upload-btn{width:100%;height:50px;border:none;border-radius:12px;cursor:pointer;background:var(--green);color:var(--bg0);font-size:13px;font-weight:900;letter-spacing:1.5px;margin-top:12px;transition:opacity .2s;}
.upload-btn:disabled{background:var(--green-dim);color:var(--text-dim);cursor:not-allowed;}
.progress-wrap{height:10px;background:var(--bg3);border-radius:5px;overflow:hidden;margin-top:14px;}
.progress-bar{height:100%;width:0%;border-radius:5px;background:linear-gradient(90deg,var(--green-dark),var(--green));transition:width .3s ease;box-shadow:0 0 8px rgba(0,230,118,.4);}
.status-msg{margin-top:10px;font-size:13px;min-height:20px;}
.status-msg.ok{color:var(--green);}
.status-msg.err{color:var(--red);}
.info-note{font-size:11px;color:var(--text-dim);line-height:1.5;margin-top:10px;}
/* Auth modal */
.modal-overlay{position:fixed;inset:0;background:rgba(0,0,0,.65);z-index:9999;display:none;align-items:center;justify-content:center;padding:20px;}
.modal-overlay.open{display:flex;}
.modal-card{width:min(420px,100%);background:var(--bg1);border-radius:20px;border:1px solid var(--border);box-shadow:0 30px 80px rgba(0,0,0,.5);overflow:hidden;}
.modal-header{padding:20px 22px;background:linear-gradient(180deg,rgba(0,230,118,.12) 0%,rgba(0,230,118,.03) 100%);border-bottom:1px solid var(--border);display:flex;align-items:center;gap:14px;}
.modal-logo{width:48px;height:48px;border-radius:14px;background:var(--green-dim);border:1.5px solid rgba(0,230,118,.4);box-shadow:0 0 24px rgba(0,230,118,.2);display:flex;align-items:center;justify-content:center;font-size:22px;}
.modal-title{font-size:18px;font-weight:900;letter-spacing:1px;}
.modal-sub{font-size:12px;color:var(--text-secondary);margin-top:2px;}
.modal-body{padding:20px 22px;}
.field-label{font-size:11px;font-weight:800;letter-spacing:1.4px;color:var(--text-secondary);text-transform:uppercase;margin-bottom:6px;}
.modal-input{width:100%;padding:11px 14px;background:var(--bg2);border:1px solid var(--border);border-radius:10px;color:var(--text-primary);font-size:14px;outline:none;transition:border-color .15s,box-shadow .15s;margin-bottom:12px;}
.modal-input:focus{border-color:var(--green);box-shadow:0 0 0 3px rgba(0,230,118,.12);}
.modal-footer{padding:16px 22px;border-top:1px solid var(--border);}
.login-btn{width:100%;height:50px;border:none;border-radius:12px;cursor:pointer;background:var(--green);color:var(--bg0);font-size:14px;font-weight:900;letter-spacing:2px;}
.login-btn:disabled{background:var(--green-dim);color:var(--text-dim);cursor:not-allowed;}
.login-err{display:none;padding:10px 12px;border-radius:8px;background:var(--red-dim);border:1px solid rgba(255,23,68,.4);color:var(--red);font-size:12px;margin-bottom:10px;}
@keyframes spin{to{transform:rotate(360deg);}}
.spinner{display:inline-block;width:16px;height:16px;border:2px solid var(--bg3);border-top-color:var(--green);border-radius:50%;animation:spin 1s linear infinite;vertical-align:middle;margin-right:6px;}
</style>
</head>
<body>

<div class="appbar">
  <div class="appbar-logo">💧</div>
  <div class="appbar-title">OTA UPDATE</div>
  <a href="/" class="back-btn">
    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:13px;height:13px"><polyline points="15 18 9 12 15 6"/></svg>
    Înapoi
  </a>
</div>

<div class="main">
  <div class="panel">
    <div class="section-label">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:14px;height:14px"><polyline points="16 16 12 12 8 16"/><line x1="12" y1="12" x2="12" y2="21"/><path d="M20.39 18.39A5 5 0 0018 9h-1.26A8 8 0 103 16.3"/></svg>
      FIRMWARE
    </div>
    <label for="fwFile">
      <div class="file-area" id="fileArea">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" style="width:24px;height:24px;margin-bottom:6px;display:block;margin-inline:auto"><polyline points="16 16 12 12 8 16"/><line x1="12" y1="12" x2="12" y2="21"/><path d="M20.39 18.39A5 5 0 0018 9h-1.26A8 8 0 103 16.3"/></svg>
        <span id="fileLabel">Selectează fișier .bin</span>
      </div>
    </label>
    <input type="file" id="fwFile" accept=".bin">
    <button class="upload-btn" id="uploadBtn" disabled>UPLOAD FIRMWARE</button>
    <div class="progress-wrap" style="display:none" id="progressWrap">
      <div class="progress-bar" id="progressBar"></div>
    </div>
    <div class="status-msg" id="statusMsg"></div>
    <div class="info-note">Dispozitivul repornește automat după un upload reușit.</div>
  </div>
</div>

<!-- Auth modal — cerut la fiecare deschidere -->
<div id="authModal" class="modal-overlay open">
  <div class="modal-card">
    <div class="modal-header">
      <div class="modal-logo">🔒</div>
      <div>
        <div class="modal-title">Autentificare OTA</div>
        <div class="modal-sub">Introduceți credențialele pentru a continua</div>
      </div>
    </div>
    <div class="modal-body">
      <div id="authErr" class="login-err"></div>
      <div class="field-label">UTILIZATOR</div>
      <input id="otaUser" class="modal-input" type="text" autocomplete="username" value="admin"/>
      <div class="field-label">PAROLĂ</div>
      <input id="otaPass" class="modal-input" type="password" autocomplete="current-password"/>
    </div>
    <div class="modal-footer">
      <button id="authBtn" class="login-btn">AUTENTIFICARE</button>
    </div>
  </div>
</div>

<script>
let authHeader = "";
let isAuthed = false;

const fwFile   = document.getElementById("fwFile");
const fileArea = document.getElementById("fileArea");
const fileLabel= document.getElementById("fileLabel");
const uploadBtn= document.getElementById("uploadBtn");
const progWrap = document.getElementById("progressWrap");
const progBar  = document.getElementById("progressBar");
const statusMsg= document.getElementById("statusMsg");
const authModal= document.getElementById("authModal");
const authErr  = document.getElementById("authErr");
const otaUser  = document.getElementById("otaUser");
const otaPass  = document.getElementById("otaPass");
const authBtn  = document.getElementById("authBtn");

function setStatus(txt, cls){
  statusMsg.textContent = txt;
  statusMsg.className = "status-msg" + (cls?" "+cls:"");
}
function setAuthErr(msg){
  if(msg){ authErr.textContent=msg; authErr.style.display="block"; }
  else authErr.style.display="none";
}

// File selector
fwFile.addEventListener("change", function(){
  if(fwFile.files.length){
    fileLabel.textContent = fwFile.files[0].name + " (" + Math.round(fwFile.files[0].size/1024) + " KB)";
    fileArea.style.borderColor = "rgba(0,230,118,.6)";
    if(isAuthed) uploadBtn.disabled = false;
  } else {
    fileLabel.textContent = "Selectează fișier .bin";
    fileArea.style.borderColor = "";
    uploadBtn.disabled = true;
  }
});

// Auth
authBtn.addEventListener("click", doAuth);
otaPass.addEventListener("keydown", function(e){ if(e.key==="Enter") doAuth(); });

async function doAuth(){
  const u = (otaUser.value||"").trim();
  const p = otaPass.value||"";
  if(!u||!p){ setAuthErr("Completează user și parolă."); return; }
  authBtn.disabled = true;
  authBtn.innerHTML = '<span class="spinner"></span>Se verifică...';
  setAuthErr("");
  authHeader = "Basic " + btoa(u + ":" + p);
  try{
    const r = await fetch("/api/status", {cache:"no-store", headers:{"Authorization":authHeader}});
    if(r.status===200){
      isAuthed = true;
      authModal.classList.remove("open");
      if(fwFile.files.length) uploadBtn.disabled = false;
      setStatus("Autentificat. Selectează fișierul .bin și apasă Upload.", "ok");
    } else {
      authHeader = "";
      setAuthErr("Credențiale incorecte.");
    }
  } catch(e){
    authHeader = "";
    setAuthErr("Eroare rețea. Reîncearcă.");
  }
  authBtn.disabled = false;
  authBtn.textContent = "AUTENTIFICARE";
}

// Upload
uploadBtn.addEventListener("click", function(){
  if(!isAuthed){ authModal.classList.add("open"); return; }
  if(!fwFile.files.length){ setStatus("Selectează un fișier .bin.", "err"); return; }
  uploadBtn.disabled = true;
  progWrap.style.display = "";
  progBar.style.width = "0%";
  setStatus("Se trimite...");
  const form = new FormData();
  form.append("update", fwFile.files[0]);
  const xhr = new XMLHttpRequest();
  xhr.open("POST", "/update", true);
  xhr.setRequestHeader("Authorization", authHeader);
  xhr.upload.onprogress = function(e){
    if(e.lengthComputable){
      const p = Math.round(e.loaded/e.total*100);
      progBar.style.width = p+"%";
      setStatus(p<100 ? "Upload: "+p+"%" : "Se scrie în flash...");
    }
  };
  xhr.onload = function(){
    if(xhr.status===200){
      setStatus("✓ Upload reușit. Repornire...", "ok");
      progBar.style.width = "100%";
      setTimeout(function(){ window.location.href="/"; }, 4000);
    } else {
      setStatus("Eroare: "+xhr.responseText, "err");
      uploadBtn.disabled = false;
    }
  };
  xhr.onerror = function(){ setStatus("Eroare rețea la upload.", "err"); uploadBtn.disabled=false; };
  xhr.send(form);
});
</script>
</body>
</html>
)rawliteral";



// ===================== AUTH =====================
static inline bool checkAuth(AsyncWebServerRequest* request) {
#if USE_BASIC_AUTH
    // We intentionally DO NOT call request->requestAuthentication() to avoid the browser's Basic-Auth popup.
    // The HTML client will handle login via its own modal and will send the Authorization header on API calls.
    if (!request->hasHeader("Authorization")) {
        const String url = request->url();
        if (url.startsWith("/api/")) request->send(401, "application/json", "{\"ok\":false,\"err\":\"auth\"}");
        else request->send(401, "text/plain", "Unauthorized");
        return false;
    }

    String h = request->header("Authorization");
    if (!h.startsWith("Basic ")) {
        const String url = request->url();
        if (url.startsWith("/api/")) request->send(401, "application/json", "{\"ok\":false,\"err\":\"auth\"}");
        else request->send(401, "text/plain", "Unauthorized");
        return false;
    }

    String b64 = h.substring(6);
    // Decode base64 "user:pass"
    unsigned char out[128];
    size_t outLen = 0;
    int rc = mbedtls_base64_decode(out, sizeof(out) - 1, &outLen,
        (const unsigned char*)b64.c_str(), b64.length());
    if (rc != 0 || outLen == 0) {
        const String url = request->url();
        if (url.startsWith("/api/")) request->send(401, "application/json", "{\"ok\":false,\"err\":\"auth\"}");
        else request->send(401, "text/plain", "Unauthorized");
        return false;
    }
    out[outLen] = 0;

    String cred = String((char*)out);
    String expected = String(AUTH_USER) + ":" + g_authPass;

    if (cred != expected) {
        const String url = request->url();
        if (url.startsWith("/api/")) request->send(401, "application/json", "{\"ok\":false,\"err\":\"auth\"}");
        else request->send(401, "text/plain", "Unauthorized");
        return false;
    }
#endif
    return true;
}

// ===================== MANUAL OVERRIDE PERSISTENCE =====================
// Persist per-relay manual override + manual state in LittleFS so it survives reboots/power loss.
static bool _loadOneManualOverrideFile(const char* path) {
    if (!LittleFS.exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f || f.size() == 0) { f.close(); return false; }
    DynamicJsonDocument doc(4096);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return false;
    JsonArray rel = doc["relays"].as<JsonArray>();
    if (rel.isNull()) return false;
    for (uint8_t r = 0; r < RELAY_COUNT; r++) {
        if (r < rel.size()) {
            JsonObject o = rel[r].as<JsonObject>();
            manualOverride[r] = o["manual"] | false;
            manualState[r]    = o["state"]  | false;
            manualEndTime[r]  = o["endTime"] | (uint32_t)0;
        }
    }
    return true;
}

static bool _writeManualOverrideFile(const char* path) {
    StaticJsonDocument<1024> doc;
    doc["v"] = 1;
    JsonArray rel = doc.createNestedArray("relays");
    for (uint8_t r = 0; r < RELAY_COUNT; r++) {
        JsonObject o = rel.createNestedObject();
        o["manual"]  = manualOverride[r];
        o["state"]   = manualState[r];
        o["endTime"] = manualEndTime[r];
    }
    String json;
    if (serializeJson(doc, json) == 0) return false;
    File f = LittleFS.open(path, "w");
    if (!f) return false;
    size_t written = f.print(json);
    f.flush();
    f.close();
    return (written == json.length());
}

static bool loadManualOverrideFromSPIFFS() {
    // Try primary file first; fall back to backup.
    if (_loadOneManualOverrideFile(MANUAL_FILE)) return true;

    String bak = String(MANUAL_FILE) + ".bak";
    if (_loadOneManualOverrideFile(bak.c_str())) {
        Serial.println("[ManualOverride] Restored from backup — re-saving primary...");
        _writeManualOverrideFile(MANUAL_FILE);
        return true;
    }
    return false;
}

static bool saveManualOverrideToSPIFFS() {
    // 1. Write backup first — if power is lost during primary write, backup is safe.
    String bak = String(MANUAL_FILE) + ".bak";
    _writeManualOverrideFile(bak.c_str());

    // 2. Write primary file.
    bool ok = _writeManualOverrideFile(MANUAL_FILE);
    if (!ok) Serial.printf("[ManualOverride] WARN: failed to write %s\n", MANUAL_FILE);
    return ok;
}

// Apply the current control policy immediately (manual overrides take precedence; otherwise schedule).
static void applyControlNow() {
    DateTime now = rtcNowSafe();
    for (uint8_t r = 0; r < RELAY_COUNT; r++) {
        bool desired = manualOverride[r] ? manualState[r] : schedules.desiredState(r, now);
        if (relays.get(r) != desired) setRelayWithLed(r, desired);
    }
}


// ===================== WiFiManager custom — implementare =====================

// ── Pagina HTML portal captiv ──────────────────────────────────────────────
static String wifiMgrPageSetup() {
    String h;
    h.reserve(5000);
    h = "<!DOCTYPE html><html lang='ro'><head>"
        "<meta charset='UTF-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>IRIGAREWEMOS Setup</title>"
        "<style>"
        "*{box-sizing:border-box;margin:0;padding:0}"
        "body{font-family:'Segoe UI',system-ui,sans-serif;background:#0f172a;"
        "color:#e2e8f0;min-height:100vh;display:flex;justify-content:center;"
        "align-items:flex-start;padding:1.2rem}"
        ".w{width:100%;max-width:450px}"
        "h1{text-align:center;color:#38bdf8;font-size:1.2rem;margin-bottom:.2rem}"
        ".sub{text-align:center;color:#475569;font-size:.78rem;margin-bottom:1.1rem}"
        ".card{background:#1e293b;border:1px solid #334155;border-radius:14px;"
        "padding:1.1rem;margin-bottom:.8rem}"
        ".ct{font-size:.7rem;color:#64748b;text-transform:uppercase;"
        "letter-spacing:.1em;margin-bottom:.7rem}"
        "label{display:block;font-size:.78rem;color:#94a3b8;margin:.5rem 0 .18rem}"
        "input[type=text],input[type=password]{width:100%;padding:.52rem .65rem;"
        "background:#0f172a;border:1px solid #334155;border-radius:8px;"
        "color:#f1f5f9;font-size:.87rem;outline:none}"
        "input:focus{border-color:#38bdf8}"
        ".nl{max-height:185px;overflow-y:auto;margin-bottom:.3rem}"
        ".ni{display:flex;align-items:center;gap:.45rem;padding:.42rem .5rem;"
        "border-radius:7px;cursor:pointer;border:1px solid transparent}"
        ".ni:hover{background:#0f172a}"
        ".ni.sel{background:#0c2440;border-color:#38bdf8}"
        ".nn{flex:1;font-size:.86rem;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
        ".nr{font-size:.7rem;color:#64748b;white-space:nowrap}"
        ".btn{width:100%;padding:.72rem;background:#0ea5e9;color:#fff;border:none;"
        "border-radius:9px;font-size:.93rem;font-weight:600;cursor:pointer;margin-top:.2rem}"
        ".btn:hover{background:#0284c7}"
        ".bsm{background:#1e3a5f;font-size:.78rem;padding:.38rem;margin-top:.35rem}"
        ".sm{text-align:center;color:#475569;font-size:.8rem;padding:.5rem}"
        ".ey{color:#f59e0b;font-size:.78rem}"
        ".en{color:#22c55e;font-size:.78rem}"
        ".tog{display:flex;align-items:center;gap:.5rem;cursor:pointer;"
        "user-select:none;margin-bottom:.5rem}"
        ".tog input{width:1rem;height:1rem;accent-color:#38bdf8;cursor:pointer}"
        ".tog span{font-size:.82rem;color:#94a3b8}"
        ".ipcfg{display:none}"
        ".row2{display:grid;grid-template-columns:1fr 1fr;gap:.5rem}"
        "</style></head><body><div class='w'>"
        "<h1>IRIGAREWEMOS &#183; Configurare WiFi</h1>"
        "<p class='sub'>Selecteaza reteaua, completeaza credentialele si apasa Conecteaza</p>"
        "<div class='card'>"
        "<div class='ct'>Retele WiFi disponibile</div>"
        "<div class='nl' id='nl'><div class='sm'>Se incarca...</div></div>"
        "<button type='button' class='btn bsm' onclick='doScan()'>Rescan</button>"
        "</div>"
        // Form POST clasic — fara fetch(), fara JS care poate esua
        "<form method='POST' action='/ap/connect'>"
        "<div class='card'>"
        "<div class='ct'>Credentiale WiFi</div>"
        "<label>Nume retea (SSID)</label>"
        "<input type='text' id='ssid' name='ssid' placeholder='Selecteaza sau scrie SSID' autocomplete='off' required>"
        "<label>Parola WiFi</label>"
        "<input type='password' name='pass' placeholder='Parola retelei' autocomplete='new-password'>"
        "</div>"
        "<div class='card'>"
        "<div class='ct'>Configurare retea (optional)</div>"
        "<label class='tog'>"
        "<input type='checkbox' id='useStatic' name='useStatic' value='1' onchange='toggleIp()'>"
        "<span>Foloseste IP static</span>"
        "</label>"
        "<div class='ipcfg' id='ipcfg'>"
        "<label>Adresa IP</label>"
        "<input type='text' id='cip' name='sip' placeholder='ex: 192.168.1.100' autocomplete='off'>"
        "<div class='row2'>"
        "<div><label>Gateway</label>"
        "<input type='text' name='sgw' value='192.168.1.1' autocomplete='off'></div>"
        "<div><label>Subnet mask</label>"
        "<input type='text' name='ssn' value='255.255.255.0' autocomplete='off'></div>"
        "</div>"
        "<div class='row2'>"
        "<div><label>DNS primar</label>"
        "<input type='text' name='sd1' value='8.8.8.8' autocomplete='off'></div>"
        "<div><label>DNS secundar</label>"
        "<input type='text' name='sd2' value='8.8.4.4' autocomplete='off'></div>"
        "</div>"
        "</div>"
        "</div>"
        "<button type='submit' class='btn'>Conecteaza</button>"
        "</form>"
        "</div>"
        "<script>"
        "function bars(r){return r>-50?'IIII':r>-65?'III.':r>-75?'II..':'I...'}"
        "function rn(nets){"
        "var el=document.getElementById('nl');"
        "if(!nets||!nets.length){el.innerHTML='<div class=\"sm\">Nicio retea.</div>';return;}"
        "nets.sort(function(a,b){return b.r-a.r});"
        "var h='';"
        "for(var i=0;i<nets.length;i++){"
        "var n=nets[i];"
        "var enc=n.e?'<span class=\"ey\">[L]</span>':'<span class=\"en\">[O]</span>';"
        "var sf=n.s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/\"/g,'&quot;');"
        "var sj=n.s.replace(/\\\\/g,'\\\\\\\\').replace(/'/g,\"\\\\'\");"
        "h+='<div class=\"ni\" onclick=\"sn2(this,\\''+sj+'\\')\">'+"
        "'<div class=\"nn\">'+sf+'</div>'+"
        "'<div class=\"nr\">'+bars(n.r)+' '+n.r+'</div>'+enc+'</div>';}"
        "el.innerHTML=h;}"
        "function sn2(el,s){"
        "document.querySelectorAll('.ni').forEach(function(e){e.classList.remove('sel')});"
        "el.classList.add('sel');"
        "document.getElementById('ssid').value=s;}"
        "function toggleIp(){"
        "var en=document.getElementById('useStatic').checked;"
        "document.getElementById('ipcfg').style.display=en?'block':'none';}"
        "async function doScan(retry){"
        "if(!retry)document.getElementById('nl').innerHTML='<div class=\"sm\">Se scaneaza...</div>';"
        "try{var r=await fetch('/ap/scan');var d=await r.json();"
        "if(d.scanning){setTimeout(function(){doScan(true);},1500);return;}"
        "rn(d);}catch(e){"
        "document.getElementById('nl').innerHTML='<div class=\"sm\">Eroare scan.</div>';}}"
        "window.onload=function(){doScan();};"
        "</script></body></html>";
    return h;
}

// ── Parser HTTP minimal pentru portalul AP (TCP raw, fara WebServer.h) ────────
// Citeste cererea de la un client WiFiClient, extrage metoda + calea + body URL-encoded.
struct ApRequest {
    String method;  // "GET" / "POST"
    String path;    // ex: "/", "/ap/scan", "/ap/connect"
    String body;    // body pentru POST (application/x-www-form-urlencoded)
};

static String apUrlDecode(const String& s) {
    String out;
    out.reserve(s.length());
    for (unsigned int i = 0; i < s.length(); i++) {
        if (s[i] == '+') { out += ' '; continue; }
        if (s[i] == '%' && i + 2 < s.length()) {
            char hi = s[i+1], lo = s[i+2];
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return 0;
            };
            out += (char)((hexVal(hi) << 4) | hexVal(lo));
            i += 2;
            continue;
        }
        out += s[i];
    }
    return out;
}

static String apGetParam(const String& body, const String& key) {
    // Cauta "key=value" in body URL-encoded
    int start = -1;
    if (body.startsWith(key + "=")) start = 0;
    else {
        int idx = body.indexOf("&" + key + "=");
        if (idx >= 0) start = idx + 1;
    }
    if (start < 0) return "";
    int eq = body.indexOf('=', start);
    if (eq < 0) return "";
    int amp = body.indexOf('&', eq + 1);
    String val = (amp < 0) ? body.substring(eq + 1) : body.substring(eq + 1, amp);
    return apUrlDecode(val);
}

static bool apReadRequest(WiFiClient& client, ApRequest& req, uint32_t timeoutMs = 800) {
    uint32_t t0 = millis();
    String raw;
    raw.reserve(512);
    // Citim pana la timeout sau conexiune inchisa
    while (millis() - t0 < timeoutMs) {
        while (client.available()) {
            char c = client.read();
            raw += c;
            t0 = millis(); // reset timeout la fiecare octet primit
        }
        // Verificam daca avem header complet (linie goala \r\n\r\n)
        int headerEnd = raw.indexOf("\r\n\r\n");
        if (headerEnd >= 0) {
            // Extragem method + path din prima linie
            int nl = raw.indexOf("\r\n");
            String firstLine = (nl > 0) ? raw.substring(0, nl) : raw;
            int sp1 = firstLine.indexOf(' ');
            int sp2 = firstLine.indexOf(' ', sp1 + 1);
            req.method = (sp1 > 0) ? firstLine.substring(0, sp1) : "GET";
            req.path   = (sp1 > 0 && sp2 > sp1) ? firstLine.substring(sp1 + 1, sp2) : "/";
            // Strip query string din path
            int qm = req.path.indexOf('?');
            if (qm >= 0) req.path = req.path.substring(0, qm);

            // Content-Length pentru body POST
            int cl = 0;
            int clIdx = raw.indexOf("Content-Length:");
            if (clIdx < 0) clIdx = raw.indexOf("content-length:");
            if (clIdx >= 0) {
                int clEnd = raw.indexOf("\r\n", clIdx);
                cl = raw.substring(clIdx + 15, clEnd).toInt();
            }
            // Citim body daca exista
            if (cl > 0) {
                String bodyStr = raw.substring(headerEnd + 4);
                uint32_t t1 = millis();
                while ((int)bodyStr.length() < cl && millis() - t1 < 500) {
                    if (client.available()) bodyStr += (char)client.read();
                    else delay(1);
                }
                req.body = bodyStr;
            }
            return true;
        }
        delay(1);
    }
    return false;
}

static void apSendResponse(WiFiClient& client, int code, const String& ctype, const String& body) {
    const char* status = (code == 200) ? "OK" : (code == 302) ? "Found" : (code == 400) ? "Bad Request" : "OK";
    String hdr = "HTTP/1.1 " + String(code) + " " + status + "\r\n";
    hdr += "Content-Type: " + ctype + "\r\n";
    hdr += "Content-Length: " + String(body.length()) + "\r\n";
    hdr += "Cache-Control: no-cache, no-store, must-revalidate\r\n";
    hdr += "Connection: close\r\n\r\n";
    client.print(hdr);
    client.print(body);
    client.flush();
}

static void apSendRedirect(WiFiClient& client, const String& location) {
    String hdr = "HTTP/1.1 302 Found\r\nLocation: " + location + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    client.print(hdr);
    client.flush();
}

// ── Procesare cerere client AP (TCP raw) ───────────────────────────────────
static void apHandleClient(WiFiClient& client) {
    ApRequest req;
    if (!apReadRequest(client, req)) { client.stop(); return; }

    // Captive portal detection paths → portal HTML
    if (req.path == "/" || req.path == "/generate_204" || req.path == "/gen_204" ||
        req.path == "/hotspot-detect.html" || req.path == "/library/test/success.html" ||
        req.path == "/ncsi.txt" || req.path == "/connecttest.txt") {
        apSendResponse(client, 200, "text/html; charset=utf-8", wifiMgrPageSetup());
    }
    else if (req.path == "/fwlink" || req.path == "/redirect") {
        apSendRedirect(client, "http://192.168.4.1/");
    }
    else if (req.path == "/ap/scan" && req.method == "GET") {
        if (wScanState == WSCAN_RUNNING) {
            apSendResponse(client, 200, "application/json", "{\"scanning\":true}");
        } else {
            if (wScanState == WSCAN_IDLE && wLastScanAt > 0) wLastScanAt = 0;
            apSendResponse(client, 200, "application/json", wScanCache);
        }
    }
    else if (req.path == "/ap/connect" && req.method == "POST") {
        String ssid     = apGetParam(req.body, "ssid");
        String pass     = apGetParam(req.body, "pass");
        String useStStr = apGetParam(req.body, "useStatic");
        String sip      = apGetParam(req.body, "sip");
        String sgw      = apGetParam(req.body, "sgw");
        String ssn      = apGetParam(req.body, "ssn");
        String sd1      = apGetParam(req.body, "sd1");
        String sd2      = apGetParam(req.body, "sd2");
        bool useStatic  = (useStStr == "1");
        if (ssid.length() == 0) {
            apSendResponse(client, 400, "text/plain", "SSID lipsa");
        } else {
            // Salvam credentialele inainte de orice altceva
            wPendingSsid   = ssid;
            wPendingPass   = pass;
            wPendingStatic = useStatic;
            wPendingIp     = sip;
            wPendingGw     = sgw.length() > 0 ? sgw : "192.168.1.1";
            wPendingSn     = ssn.length() > 0 ? ssn : "255.255.255.0";
            wPendingDns1   = sd1.length() > 0 ? sd1 : "8.8.8.8";
            wPendingDns2   = sd2.length() > 0 ? sd2 : "8.8.4.4";
            wPendingConnect = true;

            String targetIp = (useStatic && sip.length() > 0) ? sip : String("(IP DHCP)");
            String ipLine   = (useStatic && sip.length() > 0)
                ? ("IP: <b>" + sip + "</b>")
                : String("IP: <b>DHCP</b>");
            String html =
                "<!DOCTYPE html><html><head>"
                "<meta charset='UTF-8'>"
                "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<style>"
                "body{margin:0;display:flex;justify-content:center;align-items:center;"
                "min-height:100vh;background:#0f172a;font-family:sans-serif;color:#e2e8f0}"
                ".b{text-align:center;background:#1e293b;padding:2rem;border-radius:16px;"
                "max-width:380px;width:90%;border:1px solid #334155}"
                "h2{color:#38bdf8;margin-bottom:1rem}"
                "p{margin:.4rem 0;font-size:.9rem}"
                ".note{font-size:.75rem;color:#475569;margin-top:1.2rem;line-height:1.7}"
                "</style></head><body><div class='b'>"
                "<h2>&#10003; Credentiale salvate!</h2>"
                "<p>Retea: <b>" + ssid + "</b></p>"
                "<p>" + ipLine + "</p>"
                "<p class='note'>"
                "Dispozitivul reporneste in cateva secunde.<br>"
                "Reconecteaza-te la reteaua WiFi obisnuita,<br>"
                "apoi acceseaza: <b>" + targetIp + "</b>"
                "</p></div></body></html>";

            // Trimitem raspunsul si dam timp browserului sa il afiseze
            // INAINTE ca applyPendingAndRestart() sa opreasca AP-ul.
            apSendResponse(client, 200, "text/html; charset=utf-8", html);
            client.flush();
            delay(500); // timp pentru ca TCP stack-ul sa livreze pachetele
            client.stop();
            Serial.printf("[WiFiMgr] Conectare programata: SSID=%s static=%d ip=%s\n",
                ssid.c_str(), useStatic, sip.c_str());
            return;
        }
    }
    else {
        // Orice URL necunoscut → portal
        apSendResponse(client, 200, "text/html; charset=utf-8", wifiMgrPageSetup());
    }
    client.stop();
}

// ── Scan sincron — populeaza wScanCache inainte de a servi portalul ──────────
static void wifiMgrInitialScan() {
    Serial.println(F("[WiFiMgr] Scan initial (sincron)..."));
    WiFi.scanDelete();
    int n = WiFi.scanNetworks(false, false);
    if (n <= 0) {
        wScanCache = "[]";
    } else {
        String j; j.reserve(n * 60); j = "[";
        for (int i = 0; i < n; i++) {
            if (i) j += ",";
            String ssid = WiFi.SSID(i);
            ssid.replace("\\", "\\\\"); ssid.replace("\"", "\\\"");
            j += "{\"s\":\"" + ssid + "\",\"r\":" + String(WiFi.RSSI(i)) +
                 ",\"e\":" + (WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? "1" : "0") + "}";
        }
        j += "]"; wScanCache = j;
        Serial.printf("[WiFiMgr] Scan initial: %d retele.\n", n);
    }
    WiFi.scanDelete(); wScanState = WSCAN_IDLE; wLastScanAt = millis();
}

// ── Pornire mod AP (portal captiv) ─────────────────────────────────────────
static void wifiMgrStartAP() {
    wifiMgrMode = WifiMgrMode::AP;
    portalStartMs = 0;
    WiFi.disconnect(true); WiFi.mode(WIFI_OFF); delay(300);
    WiFi.mode(WIFI_AP_STA); delay(300);
    wifiMgrInitialScan();
    IPAddress apIP(192, 168, 4, 1);
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP(AP_NAME, AP_PASS_CFG, WIFICFG_AP_CHANNEL, 0, WIFICFG_AP_MAX_CONN);
    delay(500);
    Serial.printf("[WiFiMgr] AP pornit: %s  IP: %s\n", AP_NAME, apIP.toString().c_str());
    apDns.setErrorReplyCode(DNSReplyCode::NoError);
    apDns.start(WIFICFG_DNS_PORT, "*", apIP);
    apTcpServer.begin();
    Serial.println(F("[WiFiMgr] Server portal captiv pornit."));
}
// ── Scan async pentru modul AP (refresh periodic) ────────────────────────────
static void wifiMgrLoopScan() {
    uint32_t now = millis();
    if (wScanState == WSCAN_IDLE) {
        if (wLastScanAt == 0 || (now - wLastScanAt) > WSCAN_AUTO_MS) {
            WiFi.scanDelete();
            WiFi.scanNetworks(true, false);
            wScanState = WSCAN_RUNNING; wLastScanAt = now;
        }
        return;
    }
    if (wScanState == WSCAN_RUNNING) {
        if (now - wLastScanAt > 20000) {
            WiFi.scanDelete(); wScanState = WSCAN_IDLE; wLastScanAt = now; return;
        }
        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) return;
        if (n > 0) {
            String j; j.reserve(n * 60); j = "[";
            for (int i = 0; i < n; i++) {
                if (i) j += ",";
                String ssid = WiFi.SSID(i);
                ssid.replace("\\", "\\\\"); ssid.replace("\"", "\\\"");
                j += "{\"s\":\"" + ssid + "\",\"r\":" + String(WiFi.RSSI(i)) +
                     ",\"e\":" + (WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? "1" : "0") + "}";
            }
            j += "]"; wScanCache = j;
            Serial.printf("[WiFiMgr] Scan async: %d retele.\n", n);
        }
        WiFi.scanDelete(); wScanState = WSCAN_IDLE; wLastScanAt = now;
    }
}
// ── Conectare STA (folosind credentiale din NVS sau parametri) ──────────────
static bool wifiMgrConnectSTA(const String& ssid, const String& pass) {
    Serial.printf("[WiFiMgr] Conectare la '%s'...\n", ssid.c_str());
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    delay(400);
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(MDNS_HOSTNAME);       // anunta hostname-ul catre router (DHCP option 12)
    WiFi.setAutoReconnect(false); // reconectarea e gestionata de wifiReconnectTask
    delay(200);

    // Aplicam IP static DUPA WiFi.mode(WIFI_STA) si INAINTE de WiFi.begin()
    // (WiFi.mode(WIFI_OFF) reseteaza orice WiFi.config() apelat anterior)
    if (g_netCfg.staticEnabled && g_netCfg.ip.length() > 0 && g_netCfg.gateway.length() > 0) {
        IPAddress sip, sgw, ssn, sdns1, sdns2;
        if (parseIP(g_netCfg.ip, sip) &&
            parseIP(g_netCfg.gateway, sgw) &&
            parseIP(g_netCfg.subnet,  ssn) &&
            parseIP(g_netCfg.dns1,    sdns1) &&
            parseIP(g_netCfg.dns2,    sdns2)) {
            if (WiFi.config(sip, sgw, ssn, sdns1, sdns2)) {
                Serial.printf("[WiFi] IP static aplicat: %s\n", g_netCfg.ip.c_str());
            } else {
                Serial.println(F("[WiFi] WiFi.config() esuat — se foloseste DHCP."));
            }
        } else {
            Serial.println(F("[WiFi] IP static invalid — se foloseste DHCP."));
        }
    }

    WiFi.begin(ssid.c_str(), pass.c_str());

    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_CONN_TIMEOUT_MS) {
        delay(250);
        Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println(F("[WiFiMgr] Conectare ESUATA."));
        return false;
    }
    Serial.printf("[WiFiMgr] Conectat. IP: %s  GW: %s  Sub: %s\n",
        WiFi.localIP().toString().c_str(),
        WiFi.gatewayIP().toString().c_str(),
        WiFi.subnetMask().toString().c_str());
    mdnsStart();
    return true;
}

// ── Procesare clienti AP in loop: DNS + scan + TCP server ──────────────────
static void apServiceLoop() {
    apDns.processNextRequest();
    wifiMgrLoopScan();
    WiFiClient client = apTcpServer.accept();
    if (client) apHandleClient(client);
}

// ── Oprire imediata AP (portal captiv) ────────────────────────────────────
static void apStop() {
    apTcpServer.stop();
    apDns.stop();
    WiFi.softAPdisconnect(true);
    delay(200);
    Serial.println(F("[WiFiMgr] AP oprit."));
}

// ── Salvare credentiale + config IP, oprire AP, repornire imediata ──────────
// Dupa ce utilizatorul apasa "Conecteaza" in portalul captiv:
//   1. Salveaza credentialele WiFi in NVS si configuratia IP in SPIFFS
//   2. Opreste AP-ul si DNS captiv (SSID-ul "IRIGAREWEMOS" dispare imediat din lista)
//   3. Face ESP.restart() — la repornire, ESP32 citeste credentialele din NVS
//      si se conecteaza direct ca STA, fara a mai deschide portalul.
// Aceasta este singura abordare sigura: evita situatia in care WiFi.mode(WIFI_OFF)
// (necesar pentru tranzitia AP→STA) distruge socket-urile AsyncWebServer deja legate.
static void applyPendingAndRestart() {
    // 1. Salveaza credentiale WiFi in NVS, cu backup al retelei curente (fallback la esec)
    wifiPrefs.begin(NVS_WIFI_NS, false);
    String oldSsid = wifiPrefs.getString("ssid", "");
    String oldPass = wifiPrefs.getString("pass", "");
    if (oldSsid.length() > 0 && oldSsid != wPendingSsid) {
        wifiPrefs.putString("bkup_ssid", oldSsid);
        wifiPrefs.putString("bkup_pass", oldPass);
        Serial.printf("[WiFiMgr] Backup retea anterioara salvat: '%s'\n", oldSsid.c_str());
    }
    wifiPrefs.putString("ssid", wPendingSsid);
    wifiPrefs.putString("pass", wPendingPass);
    wifiPrefs.end();

    // 2. Salveaza configuratia IP (static sau DHCP) in g_netCfg si SPIFFS
    if (wPendingStatic && wPendingIp.length() > 0) {
        g_netCfg.staticEnabled = true;
        g_netCfg.ip      = wPendingIp;
        g_netCfg.gateway = wPendingGw;
        g_netCfg.subnet  = wPendingSn;
        g_netCfg.dns1    = wPendingDns1;
        g_netCfg.dns2    = wPendingDns2;
        saveNetConfigToSPIFFS();
        Serial.printf("[WiFiMgr] IP static salvat: %s gw=%s\n",
            wPendingIp.c_str(), wPendingGw.c_str());
    } else {
        g_netCfg.staticEnabled = false;
        saveNetConfigToSPIFFS();
    }

    // 3. Servim activ AP-ul 5s — browserul poate trimite cereri
    //    suplimentare dupa POST (favicon, captive portal detection).
    {
        String targetIp = (wPendingStatic && wPendingIp.length() > 0)
            ? wPendingIp : String("(IP DHCP)");
        String confirmHtml =
            "<!DOCTYPE html><html><head>"
            "<meta charset='UTF-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<style>body{margin:0;display:flex;justify-content:center;"
            "align-items:center;min-height:100vh;background:#0f172a;"
            "font-family:sans-serif;color:#e2e8f0}"
            ".b{text-align:center;background:#1e293b;padding:2rem;"
            "border-radius:16px;max-width:380px;width:90%;border:1px solid #334155}"
            "h2{color:#38bdf8;margin-bottom:1rem}"
            "p{margin:.4rem 0;font-size:.9rem}"
            ".note{font-size:.75rem;color:#475569;margin-top:1.2rem;line-height:1.7}"
            "</style></head><body><div class='b'>"
            "<h2>&#10003; Credentiale salvate!</h2>"
            "<p>Retea: <b>" + wPendingSsid + "</b></p>"
            "<p class='note'>Dispozitivul reporneste in cateva secunde.<br>"
            "Reconecteaza-te la reteaua WiFi obisnuita,<br>"
            "apoi acceseaza: <b>" + targetIp + "</b></p>"
            "</div></body></html>";
        uint32_t t0 = millis();
        while (millis() - t0 < 5000) {
            apDns.processNextRequest();
            WiFiClient c = apTcpServer.accept();
            if (c) {
                ApRequest req;
                apReadRequest(c, req);
                apSendResponse(c, 200, "text/html; charset=utf-8", confirmHtml);
                c.flush(); c.stop();
            }
            delay(5);
        }
    }
    apStop();
    delay(200);
    ESP.restart();
}

// ── Loop mod AP: apelat din loop() principal daca portalul e inca activ ────
static void wifiMgrLoop() {
    if (wifiMgrMode != WifiMgrMode::AP) return;
    if (portalStartMs == 0) portalStartMs = millis();
    if (!wPendingConnect &&
        millis() - portalStartMs > (uint32_t)PORTAL_TIMEOUT_SEC * 1000UL) {
        Serial.println(F("[WiFiMgr] Timeout portal. Continuare fara WiFi."));
        apStop();
        wifiMgrMode = WifiMgrMode::NONE;
        setNetLedState(NetLedState::FAIL);
        return;
    }
    apServiceLoop();
    if (wPendingConnect) {
        wPendingConnect = false;
        applyPendingAndRestart();
    }
}

// ── Reset credentiale WiFi din NVS + configuratie IP din SPIFFS ───────────
// Apelata la apasarea butonului WIFI_RESET_PIN (hold la boot) SAU din /api/wifi/connect.
// Dupa resetare, la urmatoarea pornire portalul captiv va solicita re-introducerea
// tuturor parametrilor de retea: SSID, parola, IP, GW, masca si DNS.
static void wifiMgrResetSettings() {
    // 1. Stergem credentialele WiFi din NVS
    wifiPrefs.begin(NVS_WIFI_NS, false);
    wifiPrefs.clear();
    wifiPrefs.end();
    Serial.println(F("[WiFiMgr] Credentiale WiFi sterse din NVS."));

    // 2. Resetam configuratia IP static: dezactivam si stergem fisierul net.json din SPIFFS.
    //    Astfel, la urmatoarea pornire prin portalul captiv, utilizatorul va trebui sa
    //    re-introduca manual IP, GW, masca si DNS (campurile vor fi goale / valori implicite).
    g_netCfg.staticEnabled = false;
    g_netCfg.ip      = "";
    g_netCfg.gateway = "";
    g_netCfg.subnet  = "255.255.255.0";
    g_netCfg.dns1    = "8.8.8.8";
    g_netCfg.dns2    = "8.8.4.4";

    if (LittleFS.exists(NET_FILE)) {
        LittleFS.remove(NET_FILE);
        Serial.println(F("[WiFiMgr] Configuratie IP (net.json) stearsa din LittleFS."));
    } else {
        Serial.println(F("[WiFiMgr] net.json absent — nimic de sters."));
    }
}

// ── Functia principala: inlocuieste setupWiFiWithAsyncWiFiManager() ─────────
static void setupWiFiWithAsyncWiFiManager() {
    // Nota: WiFi.config() (IP static) este aplicat in wifiMgrConnectSTA(),
    // DUPA WiFi.mode(WIFI_STA) si INAINTE de WiFi.begin() — ordinea corecta.
    // Nu il apelam aici deoarece WiFi.mode(WIFI_OFF/STA) din wifiMgrConnectSTA
    // ar reseta oricum orice configuratie setata prematur.

    // Buton reset: tine apasat la boot pentru stergerea credentialelor
    if (digitalRead(WIFI_RESET_PIN) == LOW) {
        uint32_t t0 = millis();
        while (digitalRead(WIFI_RESET_PIN) == LOW) {
            if (millis() - t0 > WIFI_RESET_HOLD_MS) {
                Serial.println(F("[WiFiMgr] Reset: stergere credentiale WiFi + configuratie IP + reset parola admin."));
                wifiMgrResetSettings();   // sterge NVS WiFi + net.json (IP/GW/DNS/masca)
                resetAuthToDefault();
                break;
            }
            delay(10);
        }
    }

    // Citim credentialele salvate din NVS
    wifiPrefs.begin(NVS_WIFI_NS, true);
    String savedSsid = wifiPrefs.getString("ssid", "");
    String savedPass = wifiPrefs.getString("pass", "");
    wifiPrefs.end();

    setNetLedState(NetLedState::CONNECTING);
    startNetLedBlink();

    if (savedSsid.length() > 0) {
        Serial.printf("[WiFiMgr] Credentiale NVS: SSID=%s\n", savedSsid.c_str());
        bool ok = wifiMgrConnectSTA(savedSsid, savedPass);
        if (ok) {
            wifiMgrMode = WifiMgrMode::STA;
            setNetLedState(NetLedState::OK);
            return;
        }

        // Conectare esuata la noua retea — incercam reteaua de backup (anterioara)
        Serial.println(F("[WiFiMgr] Conectare esuata la reteaua principala."));
        wifiPrefs.begin(NVS_WIFI_NS, true);
        String bkupSsid = wifiPrefs.getString("bkup_ssid", "");
        String bkupPass = wifiPrefs.getString("bkup_pass", "");
        wifiPrefs.end();

        if (bkupSsid.length() > 0) {
            Serial.printf("[WiFiMgr] Fallback la reteaua anterioara: '%s'...\n", bkupSsid.c_str());
            bool okBkup = wifiMgrConnectSTA(bkupSsid, bkupPass);
            if (okBkup) {
                // Promovam reteaua de backup ca principala si stergem backup-ul
                wifiPrefs.begin(NVS_WIFI_NS, false);
                wifiPrefs.putString("ssid", bkupSsid);
                wifiPrefs.putString("pass", bkupPass);
                wifiPrefs.remove("bkup_ssid");
                wifiPrefs.remove("bkup_pass");
                wifiPrefs.end();
                Serial.println(F("[WiFiMgr] Fallback reusit. Reteaua anterioara restaurata ca principala."));
                wifiMgrMode = WifiMgrMode::STA;
                setNetLedState(NetLedState::OK);
                return;
            }
            Serial.println(F("[WiFiMgr] Fallback esuat. Se deschide portalul captiv..."));
        } else {
            Serial.println(F("[WiFiMgr] Nicio retea de backup disponibila. Se deschide portalul captiv..."));
        }
        setNetLedState(NetLedState::FAIL);

    } else {
        // Nicio credentiala salvata deloc → portal captiv imediat
        stopNetLedBlink();
        setNetLedState(NetLedState::NO_CREDENTIALS);
        netBlinkRunning = true;
        Serial.println(F("[WiFiMgr] Nicio retea salvata. Se deschide portalul captiv..."));
    }

    // Nicio retea sau conectare esuata → mod AP / portal captiv
    setNetLedState(NetLedState::CAPTIVE_PORTAL);
    wifiMgrStartAP();

    // Portal captiv pornit. loop() gestioneaza tot prin wifiMgrLoop().
    Serial.println(F("[WiFiMgr] Portal activ. Astept credentiale in loop()..."));
}

// ===================== TIME HELPERS =====================
bool getSystemTimeTm(struct tm& out, uint32_t timeoutMs) {
    uint32_t t0 = millis();
    time_t now = 0;
    while (millis() - t0 < timeoutMs) {
        time(&now);
        if (now > 1700000000) {
            localtime_r(&now, &out);
            return true;
        }
        delay(50);
    }
    return false;
}

bool syncFromNtpToSystem() {
    Serial.println("Syncing system time from NTP...");
    setenv("TZ", TZ_INFO, 1);
    tzset();
    configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2);

    struct tm t;
    if (!getSystemTimeTm(t, 10000)) {
        Serial.println("NTP sync failed.");
        return false;
    }
    Serial.printf("NTP ok: %04d-%02d-%02d %02d:%02d:%02d\n",
        t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
        t.tm_hour, t.tm_min, t.tm_sec);
    return true;
}

void setRtcFromSystemTime() {
    struct tm t;
    if (!getSystemTimeTm(t, 1000)) return;
    DateTime newDt(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
        t.tm_hour, t.tm_min, t.tm_sec);
    if (g_i2cMutex) xSemaphoreTake(g_i2cMutex, portMAX_DELAY);
    rtc.adjust(newDt);
    if (g_i2cMutex) xSemaphoreGive(g_i2cMutex);
}

void setSystemTimeFromRtc() {
    DateTime r = rtcNowSafe();
    struct tm t {};
    t.tm_year = r.year() - 1900;
    t.tm_mon = r.month() - 1;
    t.tm_mday = r.day();
    t.tm_hour = r.hour();
    t.tm_min = r.minute();
    t.tm_sec = r.second();
    time_t tt = mktime(&t);
    struct timeval now = { .tv_sec = tt, .tv_usec = 0 };
    settimeofday(&now, nullptr);
}

// Forward declaration (defined later)
static bool internetOk();

void setupRtcAndTime() {
    Serial.println("Initializing DS3231...");
    if (!rtc.begin()) {
        Serial.println("DS3231 not found!");
        return;
    }
    if (rtc.lostPower()) {
        Serial.println("RTC lost power: setting from compile time");
        rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    }

    if (syncFromNtpToSystem()) {
        setRtcFromSystemTime();
    }
    else {
        setSystemTimeFromRtc();
    }

    lastNtpResync = millis();
}

String isoTimeNow() {
    struct tm t;
    if (!getSystemTimeTm(t, 1000)) return String("unknown");
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
        t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
        t.tm_hour, t.tm_min, t.tm_sec);
    return String(buf);
}

String isoRtcNow() {
    DateTime r = rtcNowSafe();
    char rtcbuf[32];
    snprintf(rtcbuf, sizeof(rtcbuf), "%04d-%02d-%02dT%02d:%02d:%02d",
        r.year(), r.month(), r.day(), r.hour(), r.minute(), r.second());
    return String(rtcbuf);
}

// ===================== WEB + OTA + API =====================
void setupWebServerAndOTA() {
    server.on("/", HTTP_GET, [](AsyncWebServerRequest* request) {
        AsyncWebServerResponse* response = request->beginResponse_P(200, "text/html", INDEX_HTML);
        response->addHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
        response->addHeader("Pragma", "no-cache");
        request->send(response);
        });
    server.on("/ota", HTTP_GET, [](AsyncWebServerRequest* request) {
        request->send_P(200, "text/html", OTA_HTML);
        });

    server.on("/health", HTTP_GET, [](AsyncWebServerRequest* request) {
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        });

    server.on("/time", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;
        String body = "{";
        body += "\"system\":\"" + isoTimeNow() + "\",";
        body += "\"rtc\":\"" + isoRtcNow() + "\"";
        body += "}";
        request->send(200, "application/json", body);
        });

    server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;

        DynamicJsonDocument doc(4096);
        doc["system"] = isoTimeNow();
        doc["rtc"] = isoRtcNow();
        doc["wifi"] = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("DISCONNECTED");

        doc["rssi"] = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : -127;
        doc["ssid"] = (WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : String("");
        bool internet = (WiFi.status() == WL_CONNECTED) && (millis() - lastNtpResync < (24UL * 3600UL * 1000UL));
        doc["internet"] = internet;
        doc["staticIp"] = g_netCfg.staticEnabled;

        // Environmental readings from BME280 (if present)
        JsonObject b = doc.createNestedObject("bme");
        b["ok"] = bmeOk;
        if (bmeOk) {
            if (isfinite(bmeTempC)) b["tempC"] = bmeTempC;
            if (isfinite(bmeHumPct)) b["humPct"] = bmeHumPct;
            if (isfinite(bmePressHpa)) b["pressHpa"] = bmePressHpa;
        }


        // Soil moisture (analog capacitive sensor)
        JsonObject s = doc.createNestedObject("soil");
        s["ok"] = soilOk;
        s["raw"] = soilRaw;
        if (isfinite(soilPct)) s["pct"] = soilPct;
        if (isfinite(soilVolt)) s["v"] = soilVolt;

        JsonArray rs = doc.createNestedArray("relayStates");
        for (uint8_t i = 0; i < RELAY_COUNT; i++) rs.add(relays.get(i));


        JsonArray mo = doc.createNestedArray("manualOverride");
        for (uint8_t i = 0; i < RELAY_COUNT; i++) mo.add(manualOverride[i]);

        JsonArray met = doc.createNestedArray("manualRemSec");
        uint32_t nowTs = rtcNowSafe().unixtime();
        for (uint8_t i = 0; i < RELAY_COUNT; i++) {
            uint32_t rem = (manualEndTime[i] > nowTs) ? (manualEndTime[i] - nowTs) : 0;
            met.add(rem);
        }

        String out; serializeJson(doc, out);
        request->send(200, "application/json", out);
        });




    // [REMOVED] /api/trend endpoint


    server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;

        // 16 relays * (label + days array) can exceed 4KB.
        DynamicJsonDocument doc(8192);
        JsonArray relArr = doc.createNestedArray("relays");

        for (uint8_t r = 0; r < RELAY_COUNT; r++) {
            JsonObject ro = relArr.createNestedObject();
            ro["id"]    = r;
            ro["label"] = schedules.getLabel(r);

            JsonArray days = ro.createNestedArray("days");
            for (uint8_t d = 0; d < 7; d++) {
                days.add(schedules.isDayEnabled(r, d));
            }

            JsonArray cycles = ro.createNestedArray("cycles");
            for (uint8_t c = 0; c < schedules.getCycleCount(r); c++) {
                RelaySlot slot;
                schedules.getCycle(r, c, slot);
                JsonObject co    = cycles.createNestedObject();
                co["startMin"]    = slot.startMin;
                co["durationMin"] = slot.durationMin;
            }
        }

        String out;
        serializeJson(doc, out);
        request->send(200, "application/json", out);
        });
    // Change admin password (stored in SPIFFS). Requires current password.
    server.on("/api/auth/password", HTTP_POST,
        [](AsyncWebServerRequest* request) {
            // response is sent after full body is received
        },
        nullptr,
            [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!checkAuth(request)) return;

            String* pBody = (String*)request->_tempObject;
            if (index == 0) {
                pBody = new String();
                pBody->reserve(total);
                request->_tempObject = pBody;
            }
            pBody->concat((const char*)data, len);

            if (index + len != total) return;

            String body = *pBody;
            delete pBody;
            request->_tempObject = nullptr;

            StaticJsonDocument<512> doc;
            DeserializationError err = deserializeJson(doc, body);
            body = "";

            if (err) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"bad json\"}");
                return;
            }

            String cur = doc["current"] | "";
            String np = doc["new"] | "";
            String np2 = doc["confirm"] | "";

            if (cur.length() == 0 || np.length() == 0) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"missing fields\"}");
                return;
            }
            if (cur != g_authPass) {
                request->send(403, "application/json", "{\"ok\":false,\"err\":\"Parola curent\\u0103 este incorect\\u0103.\"}");
                return;
            }
            if (np2.length() && np != np2) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"confirm mismatch\"}");
                return;
            }
            if (np.length() < 4 || np.length() > 64) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"password length 4..64\"}");
                return;
            }
            if (!saveAuthToSPIFFS(np)) {
                request->send(500, "application/json", "{\"ok\":false,\"err\":\"spiffs write failed\"}");
                return;
            }
            request->send(200, "application/json", "{\"ok\":true}");
        });


    server.on("/api/schedule", HTTP_POST,
        [](AsyncWebServerRequest* request) {
            // response is sent after full body is received
        },
        nullptr,
            [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!checkAuth(request)) return;

            String* pBody = (String*)request->_tempObject;
            if (index == 0) {
                pBody = new String();
                pBody->reserve(total);
                request->_tempObject = pBody;
            }
            pBody->concat((const char*)data, len);

            if (index + len != total) return;

            String body = *pBody;
            delete pBody;
            request->_tempObject = nullptr;

            // Parse full schedule payload (may include labels up to 24 chars).
            DynamicJsonDocument doc(8192);
            DeserializationError err = deserializeJson(doc, body);
            body = "";

            if (err) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"bad json\"}");
                return;
            }

            JsonArray relArr = doc["relays"].as<JsonArray>();
            if (relArr.isNull()) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"missing relays\"}");
                return;
            }

            for (JsonObject ro : relArr) {
                uint8_t r = ro["id"] | 0;
                if (r >= RELAY_COUNT) continue;

                const char* lbl = ro["label"] | "";
                schedules.setLabel(r, lbl);

                JsonArray days = ro["days"].as<JsonArray>();
                if (!days.isNull()) {
                    for (uint8_t d = 0; d < 7 && d < days.size(); d++) {
                        schedules.setDayEnabled(r, d, (bool)(days[d] | false));
                    }
                }

                // Cycles — new multi-cycle format
                schedules.clearCycles(r);
                JsonArray cycles = ro["cycles"].as<JsonArray>();
                if (!cycles.isNull()) {
                    for (JsonObject co : cycles) {
                        RelaySlot slot;
                        slot.startMin    = (uint16_t)(co["startMin"]    | 0);
                        slot.durationMin = (uint16_t)(co["durationMin"] | 0);
                        if (slot.durationMin > 0) schedules.addCycle(r, slot);
                    }
                } else {
                    // Backward compatibility: single slot at relay level
                    uint16_t sm  = (uint16_t)(ro["startMin"]    | 0);
                    uint16_t dur = (uint16_t)(ro["durationMin"] | 0);
                    if (dur > 0) {
                        RelaySlot slot; slot.startMin = sm; slot.durationMin = dur;
                        schedules.addCycle(r, slot);
                    }
                }
            }

            bool ok = schedules.saveToSPIFFS(SCHEDULE_FILE);
            request->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"fs\"}");
        }
        );

    server.on("/api/relay", HTTP_POST, [](AsyncWebServerRequest* request) {}, nullptr,
        [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t, size_t) {
            if (!checkAuth(request)) return;

            StaticJsonDocument<256> doc;
            if (deserializeJson(doc, data, len)) {
                request->send(400, "application/json", "{\"ok\":false}");
                return;
            }
            int id = doc["id"] | -1;
            const char* mode = doc["mode"] | ""; // "manual" (default) or "auto"
            bool on = doc["on"] | false;
            if (id < 0 || id >= RELAY_COUNT) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"bad id\"}");
                return;
            }

            if (strcmp(mode, "auto") == 0) {
                // Return this relay to scheduled control
                manualOverride[id] = false;
                manualEndTime[id]  = 0;
                saveManualOverrideToSPIFFS();
                DateTime now = rtcNowSafe();
                bool shouldOn = schedules.desiredState((uint8_t)id, now);
                bool prevOn = relays.get((uint8_t)id);
                if (prevOn != shouldOn) setRelayWithLed((uint8_t)id, shouldOn);
                relayLogAdd((uint8_t)id, shouldOn, "auto");
                request->send(200, "application/json", "{\"ok\":true,\"mode\":\"auto\"}");
                return;
            }
            {
                int durationMin = doc["durationMin"] | 0;
                setRelayWithLed((uint8_t)id, on);
                manualState[id]    = on;
                manualOverride[id] = true;
                manualEndTime[id]  = (durationMin > 0) ? (rtcNowSafe().unixtime() + (uint32_t)durationMin * 60) : 0;
                saveManualOverrideToSPIFFS();
                relayLogAdd((uint8_t)id, on, "manual");
                request->send(200, "application/json", "{\"ok\":true}");
            }
        }
    );

    server.on("/update", HTTP_POST,
        [](AsyncWebServerRequest* request) {

            // Auth verificat o singură dată (curat)
            if (!otaAuthOk(request)) {
                request->send(401, "text/plain", "Unauthorized. Deschide pagina principală și autentifică-te.");
                return;
            }

            const bool ok = !Update.hasError();

            AsyncWebServerResponse* resp =
                request->beginResponse(ok ? 200 : 500, "text/plain", ok ? "OK" : "FAIL. Check Serial.");
            resp->addHeader("Connection", "close");
            resp->addHeader("Cache-Control", "no-store");
            request->send(resp);

            if (ok) {
                Serial.println("[Log] OTA ok — adaug nota log.");
                relayLogAddSysEvent("ota", "Actualizare firmware OTA instalata");
                Serial.printf("[Log] Nota OTA adaugata. relayLogCount=%d\n", relayLogCount);
                // Reboot după ce răspunsul are timp să plece pe rețea
                otaReboot.once(1.5, []() { ESP.restart(); });
            }
        },

        [](AsyncWebServerRequest* request, const String& filename, size_t index,
            uint8_t* data, size_t len, bool final) {

                // Dacă nu e auth, nu scriem nimic și nici nu încercăm Update.* (dar nici nu "agățăm" CPU)
                if (!otaAuthOk(request)) {
                    return;
                }

                if (index == 0) {
                    Serial.printf("OTA start: %s\n", filename.c_str());
                    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                        Update.printError(Serial);
                    }
                }

                if (!Update.hasError() && len) {
                    if (Update.write(data, len) != len) {
                        Update.printError(Serial);
                    }
                }

                if (final) {
                    if (Update.end(true)) {
                        Serial.printf("OTA success: %u bytes\n", (unsigned)(index + len));
                    }
                    else {
                        Update.printError(Serial);
                    }
                }
        }
        );
    // ===================== WiFi Scan =====================
    // GET /api/wifi/scan  — scanează rețelele disponibile și returnează JSON
    server.on("/api/wifi/scan", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;

        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) {
            // scan în curs, returnăm imediat status
            request->send(202, "application/json", "{\"ok\":false,\"status\":\"scanning\"}");
            return;
        }
        if (n == WIFI_SCAN_FAILED || n < 0) {
            // pornim un nou scan asincron
            WiFi.scanNetworks(true /*async*/);
            request->send(202, "application/json", "{\"ok\":false,\"status\":\"scanning\"}");
            return;
        }

        // Avem rezultate
        DynamicJsonDocument doc(4096);
        doc["ok"] = true;
        doc["status"] = "done";
        JsonArray nets = doc.createNestedArray("networks");
        for (int i = 0; i < n; i++) {
            JsonObject net = nets.createNestedObject();
            net["ssid"]     = WiFi.SSID(i);
            net["rssi"]     = WiFi.RSSI(i);
            net["secure"]   = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
        }
        WiFi.scanDelete(); // eliberăm memoria scanului
        String out;
        serializeJson(doc, out);
        request->send(200, "application/json", out);
    });

    // ===================== WiFi Connect =====================
    // POST /api/wifi/connect  — salvează noile credențiale și reboot
    // Body JSON: { "ssid": "...", "password": "...", "staticEnabled": bool,
    //              "ip": "...", "gateway": "...", "subnet": "...", "dns1": "...", "dns2": "..." }
    server.on("/api/wifi/connect", HTTP_POST,
        [](AsyncWebServerRequest* request) {},
        nullptr,
        [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!checkAuth(request)) return;

            String* pBody = (String*)request->_tempObject;
            if (index == 0) {
                pBody = new String();
                pBody->reserve(total);
                request->_tempObject = pBody;
            }
            pBody->concat((const char*)data, len);
            if (index + len != total) return;

            String body = *pBody;
            delete pBody;
            request->_tempObject = nullptr;

            StaticJsonDocument<768> doc;
            DeserializationError err = deserializeJson(doc, body);
            body = "";
            if (err) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"bad json\"}");
                return;
            }

            String ssid = doc["ssid"] | "";
            String pass = doc["password"] | "";

            if (ssid.length() == 0 || ssid.length() > 32) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"ssid invalid\"}");
                return;
            }
            if (pass.length() > 64) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"password too long\"}");
                return;
            }

            // Parametri opționali IP static
            bool newStatic = doc["staticEnabled"] | false;
            String newIp  = doc["ip"]      | "";
            String newGw  = doc["gateway"] | "";
            String newSn  = doc["subnet"]  | "255.255.255.0";
            String newD1  = doc["dns1"]    | "8.8.8.8";
            String newD2  = doc["dns2"]    | "8.8.4.4";

            // Validare IP static dacă este activat
            if (newStatic) {
                IPAddress tmp;
                if (newIp.length() == 0 || !tmp.fromString(newIp)) {
                    request->send(400, "application/json", "{\"ok\":false,\"err\":\"IP invalid\"}");
                    return;
                }
                if (newGw.length() == 0 || !tmp.fromString(newGw)) {
                    request->send(400, "application/json", "{\"ok\":false,\"err\":\"Gateway invalid\"}");
                    return;
                }
            }

            Serial.printf("[WiFi] Schimbare retea: SSID='%s' staticEnabled=%d ip=%s\n",
                          ssid.c_str(), newStatic, newIp.c_str());

            // Actualizăm configurația de rețea DOAR dacă userul a bifat explicit IP static
            // în formularul de schimbare WiFi. Dacă checkbox-ul e debifat, păstrăm
            // g_netCfg intact (inclusiv un eventual IP static configurat anterior).
            if (newStatic) {
                g_netCfg.staticEnabled = true;
                g_netCfg.ip      = newIp;
                g_netCfg.gateway = newGw;
                g_netCfg.subnet  = newSn;
                g_netCfg.dns1    = newD1;
                g_netCfg.dns2    = newD2;
                saveNetConfigToSPIFFS();
                Serial.printf("[Net] Config IP static actualizata: ip=%s gw=%s\n",
                              newIp.c_str(), newGw.c_str());
            }
            // else: g_netCfg rămâne neschimbat — DHCP sau IP static anterior sunt păstrate.

            // Salvăm credențialele în NVS, cu backup al retelei curente (fallback la esec).
            // NU apelăm wifiMgrResetSettings() — aceea șterge și net.json (IP static).
            wifiPrefs.begin(NVS_WIFI_NS, false);
            String oldSsid = wifiPrefs.getString("ssid", "");
            String oldPass = wifiPrefs.getString("pass", "");
            if (oldSsid.length() > 0 && oldSsid != ssid) {
                wifiPrefs.putString("bkup_ssid", oldSsid);
                wifiPrefs.putString("bkup_pass", oldPass);
                Serial.printf("[WiFi] Backup retea anterioara salvat: '%s'\n", oldSsid.c_str());
            }
            wifiPrefs.putString("ssid", ssid);
            wifiPrefs.putString("pass", pass);
            wifiPrefs.end();
            // Nu apelam WiFi.begin() aici — ar rupe conexiunea TCP curenta si
            // raspunsul HTTP nu ar mai ajunge la browser ("Failed to fetch").
            // ESP.restart() va aplica noile credentiale din NVS la urmatorul boot.

            request->send(200, "application/json", "{\"ok\":true,\"msg\":\"Credentiale si configuratie retea salvate. Repornire in 2s...\"}");

            // Reboot după ce răspunsul HTTP a ajuns la client
            otaReboot.once(2.0f, []() {
                Serial.println("[WiFi] Reboot pentru aplicarea noilor credentiale...");
                ESP.restart();
            });
        }
    );

    // ===================== Reboot =====================
    server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;
        request->send(200, "application/json", "{\"ok\":true}");
        otaReboot.once(1.0f, []() { ESP.restart(); });
    });

    // ===================== Network Config (IP static) =====================
    // GET /api/net — returneaza configuratia curenta de retea + date live WiFi pentru pre-completare UI
    server.on("/api/net", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;
        StaticJsonDocument<768> doc;
        doc["staticEnabled"] = g_netCfg.staticEnabled;
        doc["ip"]      = g_netCfg.ip;
        doc["gateway"] = g_netCfg.gateway;
        doc["subnet"]  = g_netCfg.subnet;
        doc["dns1"]    = g_netCfg.dns1;
        doc["dns2"]    = g_netCfg.dns2;

        bool connected = (WiFi.status() == WL_CONNECTED);
        // IP-ul curent alocat (DHCP sau static deja aplicat)
        doc["currentIp"]  = connected ? WiFi.localIP().toString()      : String("");
        doc["currentGw"]  = connected ? WiFi.gatewayIP().toString()    : String("");
        doc["currentSn"]  = connected ? WiFi.subnetMask().toString()   : String("");
        doc["currentDns"] = connected ? WiFi.dnsIP(0).toString()       : String("");

        // Sugestie IP static: ultimul octet al IP-ului curent + 100 (ramas in aceeasi subrețea),
        // limitat la .254. Exemplu: DHCP da .101 -> sugeram .201. Deja .200+ -> sugeram .254.
        if (connected) {
            IPAddress cur = WiFi.localIP();
            uint8_t lastOctet = cur[3];
            uint8_t suggested = (lastOctet <= 154) ? (lastOctet + 100) : 254;
            char sugBuf[20];
            snprintf(sugBuf, sizeof(sugBuf), "%d.%d.%d.%d", cur[0], cur[1], cur[2], suggested);
            doc["suggestedIp"] = sugBuf;
        } else {
            doc["suggestedIp"] = String("");
        }

        String out; serializeJson(doc, out);
        request->send(200, "application/json", out);
    });

    // POST /api/net — salveaza configuratia de retea; efectiva dupa reboot
    server.on("/api/net", HTTP_POST,
        [](AsyncWebServerRequest* request) {},
        nullptr,
        [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!checkAuth(request)) return;

            String* pBody = (String*)request->_tempObject;
            if (index == 0) {
                pBody = new String();
                pBody->reserve(total);
                request->_tempObject = pBody;
            }
            pBody->concat((const char*)data, len);
            if (index + len != total) return;

            String body = *pBody;
            delete pBody;
            request->_tempObject = nullptr;

            StaticJsonDocument<512> doc;
            DeserializationError err = deserializeJson(doc, body);
            body = "";
            if (err) {
                request->send(400, "application/json", "{\"ok\":false,\"err\":\"bad json\"}");
                return;
            }

            bool en = doc["staticEnabled"] | false;
            String ip  = doc["ip"]      | "";
            String gw  = doc["gateway"] | "";
            String sn  = doc["subnet"]  | "255.255.255.0";
            String d1  = doc["dns1"]    | "8.8.8.8";
            String d2  = doc["dns2"]    | "8.8.4.4";

            // Validare de baza: daca static activat, IP si gateway trebuie sa fie valide
            if (en) {
                IPAddress tmp;
                if (!tmp.fromString(ip)) {
                    request->send(400, "application/json", "{\"ok\":false,\"err\":\"IP invalid\"}");
                    return;
                }
                if (!tmp.fromString(gw)) {
                    request->send(400, "application/json", "{\"ok\":false,\"err\":\"Gateway invalid\"}");
                    return;
                }
            }

            g_netCfg.staticEnabled = en;
            g_netCfg.ip      = ip;
            g_netCfg.gateway = gw;
            g_netCfg.subnet  = sn;
            g_netCfg.dns1    = d1;
            g_netCfg.dns2    = d2;

            if (!saveNetConfigToSPIFFS()) {
                request->send(500, "application/json", "{\"ok\":false,\"err\":\"spiffs write failed\"}");
                return;
            }
            Serial.printf("[Net] Configuratie salvata: staticEnabled=%d, ip=%s\n", en, ip.c_str());
            Serial.println(F("[Net] Repornire automata in 2 secunde..."));
            String restartMsg = en
                ? ("{\"ok\":true,\"msg\":\"Salvat. Repornire automata... Reconecteaza-te la " + ip + "\"}") 
                : String("{\"ok\":true,\"msg\":\"Salvat. Repornire automata... IP nou via DHCP.\"}");
            request->send(200, "application/json", restartMsg);
            xTaskCreate([](void*) {
                vTaskDelay(2000 / portTICK_PERIOD_MS);
                ESP.restart();
            }, "netRestart", 2048, nullptr, 1, nullptr);
        }
    );

    // GET /api/log — returns relay event log (newest first)
    server.on("/api/log", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;
        String out;
        out.reserve(relayLogCount * 80 + 16);
        out = "[";
        // Iterate newest-first: start from (relayLogWrite-1) going back relayLogCount steps
        for (int i = 0; i < relayLogCount; i++) {
            int idx = ((relayLogWrite - 1 - i) + RELAY_LOG_MAX) % RELAY_LOG_MAX;
            const RelayLogEntry& e = relayLogBuf[idx];
            if (i > 0) out += ",";
            out += "{\"ts\":\"";
            out += e.ts;
            out += "\",\"id\":";
            out += e.id;
            out += ",\"on\":";
            out += e.on ? "true" : "false";
            out += ",\"src\":\"";
            out += e.src;
            out += "\"";
            if (e.note[0]) {
                out += ",\"note\":\"";
                out += e.note;
                out += "\"";
            }
            out += "}";
        }
        out += "]";
        request->send(200, "application/json", out);
    });

    // DELETE /api/log — clears the relay event log
    server.on("/api/log", HTTP_DELETE, [](AsyncWebServerRequest* request) {
        if (!checkAuth(request)) return;
        relayLogCount = 0;
        relayLogWrite = 0;
        saveLogToSPIFFS();
        request->send(200, "application/json", "{\"ok\":true}");
    });

    // POST /api/log/note — adds a free-text note entry to the log
    server.on("/api/log/note", HTTP_POST,
        [](AsyncWebServerRequest* request) {},
        nullptr,
        [](AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!checkAuth(request)) return;
            static String* pBody = nullptr;
            if (index == 0) { if (!pBody) pBody = new String(); pBody->clear(); pBody->reserve(total); }
            for (size_t i = 0; i < len; i++) pBody->concat((char)data[i]);
            if (index + len != total) return;
            StaticJsonDocument<256> doc;
            if (deserializeJson(doc, *pBody) == DeserializationError::Ok) {
                const char* note = doc["note"] | "";
                if (note[0]) relayLogAddNote(note);
            }
            delete pBody; pBody = nullptr;
            request->send(200, "application/json", "{\"ok\":true}");
        }
    );

    server.onNotFound([](AsyncWebServerRequest* request) {
        request->send(404, "text/plain", "Not found");
        });

    server.begin();
    Serial.printf("[WEB] server.begin() apelat pe portul %u.\n", HTTP_PORT);
    Serial.printf("[WEB] WiFi status: %d  IP: %s\n",
        (int)WiFi.status(), WiFi.localIP().toString().c_str());

    // Porneste mDNS daca suntem deja conectati la STA (modul normal de functionare).
    // In modul AP (portal captiv) mDNS nu e relevant, il sarim.
    if (WiFi.status() == WL_CONNECTED) {
        mdnsStart();
    }
}


static bool internetOk() {
    if (WiFi.status() != WL_CONNECTED) return false;
    if (millis() - lastNtpResync > (24UL * 3600UL * 1000UL)) return false;
    return true;
}

// Formateaza un DateTime ca "dd/mmm/yyyy hh:mm"
static void fmtDdMmmYyyyHhMm(const DateTime& dt, char* buf, size_t bufsz) {
    snprintf(buf, bufsz, "%02d/%s/%04d %02d:%02d",
             dt.day(), MONTH_ABBR[dt.month() - 1], dt.year(), dt.hour(), dt.minute());
}

// Salveaza timestamp-ul curent in /last_ts.json
static void saveLastTimestamp() {
    DateTime now = rtcNowSafe();
    char tsBuf[20];
    fmtDdMmmYyyyHhMm(now, tsBuf, sizeof(tsBuf));
    File f = LittleFS.open(LAST_TS_FILE, "w");
    if (!f) return;
    f.printf("{\"ts\":\"%s\"}", tsBuf);
    f.close();
}

// La boot: incarca ultimul timestamp salvat, calculeaza intervalul offline si il logheaza
static void loadAndLogOfflineDuration() {
    if (!LittleFS.exists(LAST_TS_FILE)) {
        Serial.println("[LastTS] Niciun timestamp anterior salvat.");
        return;
    }
    File f = LittleFS.open(LAST_TS_FILE, "r");
    if (!f || f.size() == 0) { if (f) f.close(); return; }
    String s = f.readString(); f.close();

    StaticJsonDocument<256> doc;
    if (deserializeJson(doc, s)) return;
    const char* tsStr = doc["ts"] | "";
    if (!tsStr || strlen(tsStr) == 0) return;

    // Parseaza "dd/mmm/yyyy hh:mm"
    char monStr[4] = {};
    int dd = 0, yyyy = 0, hh = 0, mm = 0;
    if (sscanf(tsStr, "%d/%3s/%d %d:%d", &dd, monStr, &yyyy, &hh, &mm) != 5) return;
    int mon = 0;
    for (int i = 0; i < 12; i++) {
        if (strncasecmp(monStr, MONTH_ABBR[i], 3) == 0) { mon = i + 1; break; }
    }
    if (mon == 0 || yyyy < 2020) return;

    DateTime lastDt(yyyy, mon, dd, hh, mm, 0);
    DateTime bootNow = rtcNowSafe();

    if (bootNow.unixtime() < lastDt.unixtime()) {
        Serial.println("[LastTS] Timestamp anterior in viitor — ignorat.");
        return;
    }

    uint32_t diffSec = bootNow.unixtime() - lastDt.unixtime();
    uint32_t diffMin = diffSec / 60;
    uint32_t days    = diffMin / (24u * 60u);
    uint32_t hours   = (diffMin % (24u * 60u)) / 60u;
    uint32_t mins    = diffMin % 60u;

    char bootBuf[20];
    fmtDdMmmYyyyHhMm(bootNow, bootBuf, sizeof(bootBuf));

    // Format nota: "dd/mmm/yyyy hh:mm - dd/mmm/yyyy hh:mm = ddd hh:mm"
    char note[64];
    snprintf(note, sizeof(note), "%s - %s = %02lu %02lu:%02lu",
             tsStr, bootBuf, (unsigned long)days, (unsigned long)hours, (unsigned long)mins);

    Serial.printf("[LastTS] Interval offline: %s\n", note);
    relayLogAddSysEvent("offline", note);
}

void periodicNtpResync() {
    if (WiFi.status() != WL_CONNECTED) return;
    if (millis() - lastNtpResync < NTP_RESYNC_INTERVAL_MS) return;
    lastNtpResync = millis();
    ntpResyncNeeded = true;
}

// ===================== LittleFS diagnostics =====================
static void fsDiagnostic() {
    Serial.println("========== FS DIAGNOSTIC ==========");

    // 1. Flash chip info
    uint32_t chipSize = ESP.getFlashChipSize();
    uint32_t sketchSize = ESP.getSketchSize();
    Serial.printf("  Flash chip size : %u bytes (%u KB)\n", chipSize, chipSize / 1024);
    Serial.printf("  Sketch size     : %u bytes\n", sketchSize);

    // 2. Partition info
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (part) {
        Serial.printf("  SPIFFS partition : offset=0x%06X size=0x%06X (%uKB) label='%s'\n",
            part->address, part->size, part->size / 1024, part->label);
        if (part->address + part->size > chipSize) {
            Serial.println("  *** CRITICAL: partition EXTENDS BEYOND flash chip! Data cannot persist! ***");
        }
    } else {
        Serial.println("  *** CRITICAL: no SPIFFS/LittleFS partition found! ***");
    }

    // 3. LittleFS usage
    size_t total = LittleFS.totalBytes();
    size_t used  = LittleFS.usedBytes();
    Serial.printf("  LittleFS total  : %u bytes\n", total);
    Serial.printf("  LittleFS used   : %u bytes\n", used);

    // 4. List all files
    Serial.println("  --- Files on LittleFS ---");
    File root = LittleFS.open("/");
    if (root && root.isDirectory()) {
        File f = root.openNextFile();
        int count = 0;
        while (f) {
            Serial.printf("    %s  (%u bytes)\n", f.name(), f.size());
            count++;
            f = root.openNextFile();
        }
        if (count == 0) Serial.println("    (empty — no files)");
    } else {
        Serial.println("    (cannot open root directory)");
    }

    // 5. Quick read test — read first 80 chars of schedule.json
    const char* testFiles[] = {"/schedule.json", "/schedule.json.bak",
                               "/auth.json", "/net.json", "/manual_override.json"};
    for (auto tf : testFiles) {
        if (LittleFS.exists(tf)) {
            File f = LittleFS.open(tf, "r");
            if (f && f.size() > 0) {
                char buf[81] = {0};
                size_t n = f.readBytes(buf, 80);
                buf[n] = 0;
                Serial.printf("  [%s] first %u bytes: %s%s\n", tf, n, buf, (f.size() > 80 ? "..." : ""));
                f.close();
            } else {
                Serial.printf("  [%s] exists but empty or cannot open\n", tf);
            }
        }
    }

    // 6. Write-read verification test
    const char* testPath = "/_diag_test.tmp";
    const char* testData = "LFS_OK_12345";
    bool writeOk = false, readOk = false;
    {
        File f = LittleFS.open(testPath, "w");
        if (f) {
            size_t w = f.print(testData);
            f.flush();
            f.close();
            writeOk = (w == strlen(testData));
        }
    }
    if (writeOk) {
        File f = LittleFS.open(testPath, "r");
        if (f) {
            String s = f.readString();
            f.close();
            readOk = (s == testData);
        }
        LittleFS.remove(testPath);
    }
    Serial.printf("  Write-read test : write=%s read=%s\n",
        writeOk ? "OK" : "FAIL", readOk ? "OK" : "FAIL");
    if (!readOk) {
        Serial.println("  *** CRITICAL: LittleFS cannot reliably store data! ***");
    }

    Serial.println("====================================");
}

// ===================== Arduino setup/loop =====================
void setup() {
    Serial.begin(115200);
    delay(1500); // give Serial Monitor time to attach
    rgbSetup();
    setNetLedState(NetLedState::CONNECTING);
    pinMode(WIFI_RESET_PIN, INPUT_PULLUP);

    Serial.println("\nBooting Wemos LOLIN32 (ESP32)...");

    Serial.println("Mounting LittleFS...");
    bool spiffsOk = false;
    for (int attempt = 0; attempt < 3 && !spiffsOk; attempt++) {
        if (attempt > 0) {
            Serial.printf("  Retry %d/2 after 500ms delay...\n", attempt);
            delay(500);
        }
        spiffsOk = LittleFS.begin(false);
    }
    if (!spiffsOk) {
        Serial.println("⚠ LittleFS mount FAILED after 3 attempts.");
        Serial.println("  NOT formatting — existing data may be recoverable.");
        Serial.println("  System will run with defaults (no persistence).");
    }
    else {
        Serial.println("✓ LittleFS mounted OK.");
    }

    // Run full filesystem diagnostic at every boot
    if (spiffsOk) fsDiagnostic();

    // Load admin password (may be stored in SPIFFS)
    if (spiffsOk) loadAuthFromSPIFFS();
    else g_authPass = AUTH_PASS_DEFAULT;


    g_i2cMutex = xSemaphoreCreateMutex();

    Wire.begin(I2C_SDA, I2C_SCL);
    bmeInit();
    soilInit();
    if (!bmeOk) {
        Serial.println("BME280 init failed (addr 0x76/0x77). Status will show '-' for env values.");
    }
    else {
        bmeTick();
        soilTick();

        // Persist BME280 trend even if UI is not open (1 sample/min)
        if (bmeOk && isfinite(bmeTempC) && isfinite(bmeHumPct) && isfinite(bmePressHpa)) {
        }
    }

    if (!relays.begin()) Serial.println("Relay expander(s) init failed. Check I2C addresses.");
    if (!relayLeds.begin()) Serial.println("LED expander init failed. Check I2C address LED_ADDR.");
    relays.allOff();
    relayLeds.allOff();
    syncAllRelayLeds();

    bool loadOk = schedules.loadFromSPIFFS(SCHEDULE_FILE);

    if (!loadOk) {
        // Only create defaults if NEITHER primary NOR backup exist (first boot).
        // If a file exists but is corrupt, do NOT overwrite — it may be partially
        // recoverable and overwriting would destroy the data permanently.
        String bak = String(SCHEDULE_FILE) + ".bak";
        if (!LittleFS.exists(SCHEDULE_FILE) && !LittleFS.exists(bak.c_str())) {
            Serial.println("[Schedule] First boot — creating default schedule.json...");
            schedules.saveToSPIFFS(SCHEDULE_FILE);
        } else {
            Serial.println("[Schedule] WARN: schedule load failed but file(s) exist on disk. Using defaults in RAM (files preserved).");
        }
    }

    if (!loadManualOverrideFromSPIFFS()) {
        // First boot or file missing/corrupt: keep defaults and create the file.
        saveManualOverrideToSPIFFS();
    }

    loadLogFromSPIFFS();

    // Incarcam configuratia de retea (IP static) din SPIFFS inainte de conectarea WiFi.
    if (loadNetConfigFromSPIFFS()) {
        Serial.printf("[Net] Config retea incarcata: staticEnabled=%d ip=%s gw=%s sn=%s\n",
            g_netCfg.staticEnabled, g_netCfg.ip.c_str(),
            g_netCfg.gateway.c_str(), g_netCfg.subnet.c_str());
    } else {
        Serial.println("[Net] net.json absent — se foloseste DHCP.");
    }

    setupWiFiWithAsyncWiFiManager();
    setupRtcAndTime();
    loadAndLogOfflineDuration(); // calculeaza si logheza intervalul offline fata de ultima rulare
    saveLastTimestamp();         // salveaza timestamp-ul de start al acestei sesiuni

    // Inregistreaza motivul repornirii in jurnal (dupa initializarea RTC pentru timestamp corect)
    {
        esp_reset_reason_t reason = esp_reset_reason();
        const char* reasonStr;
        switch (reason) {
            case ESP_RST_POWERON:  reasonStr = "alimentare"; break;
            case ESP_RST_SW:       reasonStr = "SW reset"; break;
            case ESP_RST_PANIC:    reasonStr = "crash/panic"; break;
            case ESP_RST_INT_WDT:  reasonStr = "WDT intrerupere"; break;
            case ESP_RST_TASK_WDT: reasonStr = "WDT task"; break;
            case ESP_RST_WDT:      reasonStr = "WDT"; break;
            case ESP_RST_BROWNOUT: reasonStr = "brownout"; break;
            default:               reasonStr = "alt motiv"; break;
        }
        char bootNote[64];
        snprintf(bootNote, sizeof(bootNote), "Pornire dispozitiv (%s)", reasonStr);
        Serial.printf("[Log] Adaug nota boot: %s\n", bootNote);
        relayLogAddSysEvent("boot", bootNote);
        Serial.printf("[Log] Nota boot adaugata. relayLogCount=%d\n", relayLogCount);
    }

    // Ensure relays immediately reflect persisted manual overrides (or schedule) after boot.
    applyControlNow();
    setupWebServerAndOTA();

    // Porneste task-ul de reconectare WiFi in fundal (FreeRTOS).
    // Stack 4KB este suficient; prioritate 1 (sub loop care e la 1, dar se preempts corect).
    xTaskCreate(
        wifiReconnectTask,
        "WiFiReconnect",
        4096,
        nullptr,
        1,
        &wifiReconnectTaskHandle
    );
    Serial.println("[WiFi] Task reconectare pornit.");

    Serial.println("Ready.");
    Serial.println("Open: http://<ESP32_IP>:8080/ (protected UI)");
}

void loop() {
    wifiMgrLoop();   // proceseaza portalul captiv AP daca e activ (mod AP dupa timeout)
    netLedTick();
    periodicNtpResync();
    bmeTick();

    // Salveaza timestamp-ul curent in /last_ts.json la fiecare minut
    if (millis() - lastTsSaveMs >= TS_SAVE_INTERVAL_MS) {
        lastTsSaveMs = millis();
        saveLastTimestamp();
    }

    // Persist BME280 trend even if UI is not open (1 sample/min)
    if (bmeOk && isfinite(bmeTempC) && isfinite(bmeHumPct) && isfinite(bmePressHpa)) {
    }

    // LED-ul de retea este gestionat de wifiReconnectTask (in fundal).
    // Actualizam doar la schimbari bruste (ex: prima conectare la boot).
    static wl_status_t lastWifi = WL_IDLE_STATUS;
    wl_status_t st = WiFi.status();
    if (st != lastWifi) {
        lastWifi = st;
        // Task-ul de reconectare va seta starea LED la urmatoarea iteratie;
        // actualizam si aici pentru reactie imediata la conectarea initiala.
        if (st == WL_CONNECTED) setNetLedState(NetLedState::OK);
        // NU setam FAIL aici - lasam task-ul sa gestioneze reconectarea
    }
    static uint32_t lastApply = 0;
    if (millis() - lastApply > 1000) {
        lastApply = millis();
        DateTime now = rtcNowSafe();
        for (uint8_t r = 0; r < RELAY_COUNT; r++) {
            if (manualOverride[r]) {
                // Verifica daca timer-ul a expirat
                if (manualEndTime[r] > 0 && now.unixtime() >= manualEndTime[r]) {
                    manualOverride[r] = false;
                    manualEndTime[r]  = 0;
                    saveManualOverrideToSPIFFS();
                    bool shouldOn = schedules.desiredState(r, now);
                    if (relays.get(r) != shouldOn) setRelayWithLed(r, shouldOn);
                    relayLogAdd(r, shouldOn, "timer");
                } else {
                    if (relays.get(r) != manualState[r]) setRelayWithLed(r, manualState[r]);
                }
            }
            else {
                bool shouldOn = schedules.desiredState(r, now);
                if (relays.get(r) != shouldOn) {
                    setRelayWithLed(r, shouldOn);
                    relayLogAdd(r, shouldOn, "schedule");
                }
            }
        }
    }
}