// Headless GPS + Wi-Fi (incl. Wi-Fi 6 / 802.11ax) wardriving logger for the
// Seeed XIAO ESP32-C6 with an M5Stack GPS unit. No display, no buttons.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <PubSubClient.h>
#include <TinyGPS++.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <sys/time.h>
#include <time.h>
#include <vector>
#include "config.h"

namespace {
constexpr char kWiglePath[] = "/wardrive.csv";
constexpr char kWifi6Path[] = "/wifi6.csv";
constexpr char kGpsPath[] = "/gps.jsonl";
constexpr char kWigleHost[] = "api.wigle.net";
constexpr char kWigleUploadPath[] = "/api/v2/file/upload";
constexpr uint16_t kMaxScanResults = 64;
constexpr time_t kMinValidTime = 1577836800;  // 2020-01-01

const char *const kExcludedSsids[] = EXCLUDED_SSIDS;

HardwareSerial gpsSerial(1);
TinyGPSPlus gps;
WebServer webServer(80);
WiFiClient mqttNet;
PubSubClient mqttClient(mqttNet);

uint32_t lastGpsLog = 0;
uint32_t lastWifiScan = 0;
uint32_t lastUploadAttempt = 0;
uint32_t lastGpsClockSync = 0;
uint32_t lastScanFlash = 0;
uint32_t gpsRecords = 0;
uint32_t wifiRecords = 0;
uint32_t wifi6Records = 0;
uint32_t lastScanTotal = 0;
uint32_t lastScanWifi6 = 0;
bool homeAvailable = false;
bool ntpStarted = false;
bool webRunning = false;
bool storageMounted = false;
bool storageOk = false;
String lastStatus = "Starting";

// ---------- Status LED (only user feedback) ----------
void setLed(bool on) {
    digitalWrite(STATUS_LED_PIN, (on != (bool)STATUS_LED_ACTIVE_LOW) ? HIGH : LOW);
}

// No GPS fix: slow blink. Fix: LED off with a flash after each scan.
// Connected to home Wi-Fi: solid on. Storage problem: rapid blink.
void updateLed(bool fix) {
    const uint32_t now = millis();
    if (!storageOk) {
        setLed((now / 100) % 2 == 0);
    } else if (WiFi.status() == WL_CONNECTED) {
        setLed(true);
    } else if (!fix) {
        setLed((now / 500) % 2 == 0);
    } else {
        setLed(now - lastScanFlash < 150);
    }
}

// ---------- Time ----------
bool hasValidFix() {
    return gps.location.isValid() && gps.location.age() < 10000;
}

void syncClockFromGps() {
    if (!gps.date.isValid() || !gps.time.isValid() || gps.time.age() > 2000 ||
        gps.date.year() < 2020) return;
    if (lastGpsClockSync != 0 && millis() - lastGpsClockSync < 60000) return;
    lastGpsClockSync = millis();

    struct tm utc = {};
    utc.tm_year = gps.date.year() - 1900;
    utc.tm_mon = gps.date.month() - 1;
    utc.tm_mday = gps.date.day();
    utc.tm_hour = gps.time.hour();
    utc.tm_min = gps.time.minute();
    utc.tm_sec = gps.time.second();
    struct timeval tv = {};
    tv.tv_sec = timegm(&utc);
    settimeofday(&tv, nullptr);
}

bool clockValid() { return time(nullptr) >= kMinValidTime; }

uint32_t unixTime() {
    return clockValid() ? (uint32_t)time(nullptr) : millis() / 1000;
}

String isoTime() {
    if (!clockValid()) return String(millis());
    const time_t now = time(nullptr);
    struct tm utc;
    gmtime_r(&now, &utc);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return String(buffer);
}

// ---------- Helpers ----------
String csvEscape(const String &value) {
    String result;
    result.reserve(value.length() + 4);
    for (size_t i = 0; i < value.length(); ++i) {
        const char c = value[i];
        if (c == '"') result += '"';
        if (c == '\r' || c == '\n') continue;
        result += c;
    }
    return result;
}

String bssidString(const uint8_t *b) {
    char buffer[18];
    snprintf(buffer, sizeof(buffer), "%02x:%02x:%02x:%02x:%02x:%02x",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    return String(buffer);
}

const char *authMode(wifi_auth_mode_t mode) {
    switch (mode) {
        case WIFI_AUTH_OPEN: return "OPEN";
        case WIFI_AUTH_WEP: return "WEP";
        case WIFI_AUTH_WPA_PSK: return "WPA_PSK";
        case WIFI_AUTH_WPA2_PSK: return "WPA2_PSK";
        case WIFI_AUTH_WPA_WPA2_PSK: return "WPA_WPA2_PSK";
        case WIFI_AUTH_ENTERPRISE: return "WPA2_ENTERPRISE";
        case WIFI_AUTH_WPA3_PSK: return "WPA3_SAE";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2_WPA3_SAE";
        case WIFI_AUTH_WAPI_PSK: return "WAPI_PSK";
        case WIFI_AUTH_OWE: return "OWE";
        case WIFI_AUTH_WPA3_ENT_192: return "WPA3_ENTERPRISE_192";
        default: return "UNKNOWN";
    }
}

bool isHomeNetwork(const wifi_ap_record_t &ap) {
    if (String((const char *)ap.ssid) != HOME_AP_SSID) return false;
    if (strlen(HOME_AP_BSSID) == 0) return true;
    return bssidString(ap.bssid).equalsIgnoreCase(HOME_AP_BSSID);
}

bool isExcludedSsid(const String &ssid) {
    for (const char *excluded : kExcludedSsids) {
        if (ssid == excluded) return true;
    }
    return false;
}

bool storageHasRoom() {
    return LittleFS.totalBytes() - LittleFS.usedBytes() >= MIN_FREE_STORAGE_BYTES;
}

// ---------- Logging ----------
void appendGpsRecord() {
    if (!hasValidFix() || !storageOk) return;
    File file = LittleFS.open(kGpsPath, FILE_APPEND);
    if (!file) {
        lastStatus = "GPS file open failed";
        return;
    }
    JsonDocument doc;
    doc["_type"] = "location";
    doc["tid"] = "C6";
    doc["tst"] = unixTime();
    doc["lat"] = gps.location.lat();
    doc["lon"] = gps.location.lng();
    doc["alt"] = gps.altitude.isValid() ? gps.altitude.meters() : 0;
    doc["acc"] = gps.hdop.isValid() ? gps.hdop.hdop() : 0;
    doc["vac"] = gps.speed.isValid() ? gps.speed.kmph() : 0;
    doc["sat"] = gps.satellites.isValid() ? gps.satellites.value() : 0;
    doc["ts"] = isoTime();
    serializeJson(doc, file);
    file.println();
    file.close();
    ++gpsRecords;
}

void writeWigleHeader(File &file) {
    file.println("WigleWifi-1.6,appRelease=GPS-Wigle-C6,model=XIAO ESP32-C6,release=1.0,device=ESP32-C6,display=none,board=XIAO ESP32-C6,brand=Seeed");
    file.println("MAC,SSID,AuthMode,FirstSeen,Channel,Frequency,RSSI,CurrentLatitude,CurrentLongitude,AltitudeMeters,AccuracyMeters,RCOIs,MfgrId,Type");
}

// Wigle's CSV format has no PHY field, so 802.11ax APs go into a sidecar file.
void writeWifi6Header(File &file) {
    file.println("MAC,SSID,AuthMode,FirstSeen,Channel,Frequency,RSSI,CurrentLatitude,CurrentLongitude,AltitudeMeters,AccuracyMeters,BssColor,BssColorDisabled,Phy");
}

uint8_t phyBitsOf(const wifi_ap_record_t &ap) {
    return (ap.phy_11b ? 1 : 0) | (ap.phy_11g ? 2 : 0) | (ap.phy_11n ? 4 : 0) |
           (ap.phy_11ax ? 8 : 0);
}

String phyString(const wifi_ap_record_t &ap) {
    String phy;
    if (ap.phy_11b) phy += "b";
    if (ap.phy_11g) phy += "g";
    if (ap.phy_11n) phy += "n";
    if (ap.phy_11ax) phy += "ax";
    return phy;
}

void appendWifiRecords(const wifi_ap_record_t *aps, uint16_t count) {
    File wigle = LittleFS.open(kWiglePath, FILE_APPEND);
    if (!wigle) {
        lastStatus = "Wigle file open failed";
        return;
    }
    if (wigle.size() == 0) writeWigleHeader(wigle);

    File wifi6;
    if (WIFI6_LOG_ENABLED) {
        wifi6 = LittleFS.open(kWifi6Path, FILE_APPEND);
        if (wifi6 && wifi6.size() == 0) writeWifi6Header(wifi6);
    }

    const String timestamp = isoTime();
    const double alt = gps.altitude.isValid() ? gps.altitude.meters() : 0.0;
    const double acc = gps.hdop.isValid() ? gps.hdop.hdop() : 0.0;
    for (uint16_t i = 0; i < count; ++i) {
        const wifi_ap_record_t &ap = aps[i];
        const String ssid = String((const char *)ap.ssid);
        if (isHomeNetwork(ap) || isExcludedSsid(ssid)) continue;
        const int channel = ap.primary;
        const int frequency = 2407 + channel * 5;
        const String mac = bssidString(ap.bssid);
        wigle.printf("%s,\"%s\",[%s],%s,%d,%d,%d,%.6f,%.6f,%.2f,%.2f,,,WIFI\n",
                     mac.c_str(), csvEscape(ssid).c_str(), authMode(ap.authmode),
                     timestamp.c_str(), channel, frequency, ap.rssi,
                     gps.location.lat(), gps.location.lng(), alt, acc);
        ++wifiRecords;
        if (ap.phy_11ax && wifi6) {
            wifi6.printf("%s,\"%s\",[%s],%s,%d,%d,%d,%.6f,%.6f,%.2f,%.2f,%u,%u,%s\n",
                         mac.c_str(), csvEscape(ssid).c_str(), authMode(ap.authmode),
                         timestamp.c_str(), channel, frequency, ap.rssi,
                         gps.location.lat(), gps.location.lng(), alt, acc,
                         (unsigned)ap.he_ap.bss_color,
                         (unsigned)ap.he_ap.bss_color_disabled,
                         phyString(ap).c_str());
            ++wifi6Records;
        }
    }
    wigle.close();
    if (wifi6) wifi6.close();
}

// ---------- Scanning ----------
void scanNetworks() {
    wifi_scan_config_t cfg = {};
    cfg.show_hidden = true;
    cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    cfg.scan_time.active.min = 80;
    cfg.scan_time.active.max = 150;

    lastScanFlash = millis();
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        lastStatus = "Scan failed";
        return;
    }
    uint16_t count = kMaxScanResults;
    wifi_ap_record_t *aps =
        (wifi_ap_record_t *)calloc(kMaxScanResults, sizeof(wifi_ap_record_t));
    if (!aps) return;
    if (esp_wifi_scan_get_ap_records(&count, aps) != ESP_OK) count = 0;
    // Drain anything beyond the buffer so the driver releases its memory.
    esp_wifi_clear_ap_list();

    homeAvailable = false;
    uint32_t wifi6Count = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (isHomeNetwork(aps[i])) homeAvailable = true;
        if (aps[i].phy_11ax) ++wifi6Count;
    }
    lastScanTotal = count;
    lastScanWifi6 = wifi6Count;

    if (count > 0 && hasValidFix() && storageOk) {
        appendWifiRecords(aps, count);
        lastStatus = String("Scanned ") + count + " APs (" + wifi6Count + " Wi-Fi 6)";
    } else if (count > 0) {
        lastStatus = "GPS/storage unavailable; APs skipped";
    }
    free(aps);
}

// ---------- Connectivity ----------
void onNtpSync(struct timeval *) {}

bool connectHome() {
    WiFi.begin(HOME_AP_SSID, HOME_AP_PASSWORD);
    const uint32_t deadline = millis() + HOME_CONNECT_TIMEOUT_SECONDS * 1000UL;
    while (WiFi.status() != WL_CONNECTED && millis() < deadline) {
        while (gpsSerial.available()) gps.encode(gpsSerial.read());
        updateLed(hasValidFix());
        delay(50);
    }
    if (WiFi.status() != WL_CONNECTED) {
        WiFi.disconnect(false);
        return false;
    }
    if (!ntpStarted) {
        sntp_set_time_sync_notification_cb(onNtpSync);
        configTime(0, 0, "pool.ntp.org", "time.nist.gov");
        ntpStarted = true;
    }
    return true;
}

void mqttUpdate() {
    if (strlen(MQTT_SERVER) == 0 || strlen(MQTT_DEVICE_NAME) == 0) return;
    if (WiFi.status() != WL_CONNECTED) return;
    if (mqttClient.connected()) {
        mqttClient.loop();
        return;
    }
    static uint32_t lastAttempt = 0;
    if (lastAttempt != 0 && millis() - lastAttempt < 15000) return;
    lastAttempt = millis();
    mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
    char clientId[64];
    snprintf(clientId, sizeof(clientId), "esp32c6_%s_%06X", MQTT_DEVICE_NAME,
             (unsigned)(ESP.getEfuseMac() & 0xFFFFFF));
    const bool ok = strlen(MQTT_USERNAME) > 0
        ? mqttClient.connect(clientId, MQTT_USERNAME, MQTT_PASSWORD)
        : mqttClient.connect(clientId);
    if (ok) {
        const String topic = String("stat/") + MQTT_DEVICE_NAME + "/init";
        const String payload = "{\"ip\":\"" + WiFi.localIP().toString() +
                               "\",\"mac\":\"" + WiFi.macAddress() + "\"}";
        mqttClient.publish(topic.c_str(), payload.c_str(), false);
    }
}

void mqttPublishStats() {
    if (!mqttClient.connected()) return;
    JsonDocument doc;
    doc["gps_fix"] = hasValidFix();
    doc["satellites"] = gps.satellites.isValid() ? gps.satellites.value() : 0;
    doc["wifi_records"] = wifiRecords;
    doc["wifi6_records"] = wifi6Records;
    doc["gps_records"] = gpsRecords;
    String payload;
    serializeJson(doc, payload);
    const String topic = String("stat/") + MQTT_DEVICE_NAME + "/stats";
    mqttClient.publish(topic.c_str(), payload.c_str(), false);
}

// ---------- Uploads ----------
bool uploadWigle() {
    if (strlen(WIGLE_BASIC_TOKEN) == 0 || !LittleFS.exists(kWiglePath)) return true;
    File file = LittleFS.open(kWiglePath, FILE_READ);
    if (!file) return false;

    WiFiClientSecure client;
    client.setInsecure();
    if (!client.connect(kWigleHost, 443)) {
        file.close();
        return false;
    }
    const String boundary = String("GPSC6") + String(esp_random(), HEX);
    const String prefix = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"wardrive.csv\"\r\nContent-Type: text/csv\r\n\r\n";
    const String suffix = "\r\n--" + boundary + "--\r\n";
    client.printf("POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Basic %s\r\nUser-Agent: GPS-Wigle-C6/1.0\r\nContent-Type: multipart/form-data; boundary=%s\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                  kWigleUploadPath, kWigleHost, WIGLE_BASIC_TOKEN, boundary.c_str(),
                  (unsigned)(prefix.length() + file.size() + suffix.length()));
    client.print(prefix);
    uint8_t buffer[512];
    while (file.available()) {
        const size_t read = file.read(buffer, sizeof(buffer));
        if (read) client.write(buffer, read);
    }
    client.print(suffix);
    file.close();
    const String response = client.readString();
    client.stop();
    if (response.indexOf("\"success\":true") < 0 && response.indexOf(" 200 ") < 0) return false;
    LittleFS.remove(kWiglePath);
    return true;
}

bool uploadGps() {
    if (strlen(GPS_API_URL) == 0 || !LittleFS.exists(kGpsPath)) return true;
    File file = LittleFS.open(kGpsPath, FILE_READ);
    if (!file) return false;

    const bool asJson = String(GPS_API_FORMAT) == "json";
    String body;
    body.reserve(file.size() + 2);
    if (asJson) {
        body = "[";
        bool first = true;
        while (file.available()) {
            String line = file.readStringUntil('\n');
            line.trim();
            if (line.length() == 0) continue;
            if (!first) body += ",";
            body += line;
            first = false;
        }
        body += "]";
    } else {
        body = file.readString();
    }
    file.close();

    WiFiClientSecure secure;
    secure.setInsecure();
    WiFiClient plain;
    HTTPClient http;
    const String url = GPS_API_URL;
    const bool begun = url.startsWith("https") ? http.begin(secure, url) : http.begin(plain, url);
    if (!begun) return false;
    http.addHeader("Content-Type", asJson ? "application/json" : "application/jsonl");
    if (strlen(GPS_API_BEARER_TOKEN) > 0)
        http.addHeader("Authorization", String("Bearer ") + GPS_API_BEARER_TOKEN);
    const int code = http.POST(body);
    http.end();
    if (code < 200 || code >= 300) return false;
    LittleFS.remove(kGpsPath);
    return true;
}

void uploadPending() {
    if (lastUploadAttempt != 0 &&
        millis() - lastUploadAttempt < UPLOAD_RETRY_SECONDS * 1000UL) return;
    lastUploadAttempt = millis();
    const bool wigleOk = uploadWigle();
    const bool gpsOk = uploadGps();
    lastStatus = wigleOk && gpsOk ? "Uploads complete" : "Upload retry pending";
    mqttPublishStats();
}

// ---------- Web (home network only, read-only, unauthenticated) ----------
void handleStats() {
    JsonDocument doc;
    doc["status"] = lastStatus;
    doc["gps_fix"] = hasValidFix();
    doc["satellites"] = gps.satellites.isValid() ? gps.satellites.value() : 0;
    doc["wifi_records"] = wifiRecords;
    doc["wifi6_records"] = wifi6Records;
    doc["gps_records"] = gpsRecords;
    doc["last_scan_aps"] = lastScanTotal;
    doc["last_scan_wifi6"] = lastScanWifi6;
    doc["free_bytes"] = LittleFS.totalBytes() - LittleFS.usedBytes();
    doc["ip"] = WiFi.localIP().toString();
    doc["uptime_s"] = millis() / 1000;
    String payload;
    serializeJson(doc, payload);
    webServer.send(200, "application/json", payload);
}

void sendFile(const char *path) {
    if (!LittleFS.exists(path)) {
        webServer.send(404, "text/plain", "No data");
        return;
    }
    File file = LittleFS.open(path, FILE_READ);
    webServer.streamFile(file, "text/csv");
    file.close();
}

void startWebServer() {
    if (webRunning) return;
    webServer.on("/", HTTP_GET, handleStats);
    webServer.on("/api/stats", HTTP_GET, handleStats);
    webServer.on("/wardrive.csv", HTTP_GET, []() { sendFile(kWiglePath); });
    webServer.on("/wifi6.csv", HTTP_GET, []() { sendFile(kWifi6Path); });
    webServer.begin();
    webRunning = true;
}
}  // namespace

void setup() {
    pinMode(STATUS_LED_PIN, OUTPUT);
    setLed(true);
    Serial.begin(115200);
    gpsSerial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    storageMounted = LittleFS.begin(true);
    storageOk = storageMounted;

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);
    // Explicitly enable 802.11b/g/n/ax so Wi-Fi 6 APs are fully scanned.
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                           WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AX);
    delay(100);
    Serial.println("XIAO ESP32-C6 GPS/Wigle logger booted");
}

void loop() {
    while (gpsSerial.available()) gps.encode(gpsSerial.read());
    syncClockFromGps();
    mqttUpdate();

    const uint32_t now = millis();
    storageOk = storageMounted && storageHasRoom();
    const bool fix = hasValidFix();

    if (fix && (lastGpsLog == 0 || now - lastGpsLog >= GPS_LOG_INTERVAL_SECONDS * 1000UL)) {
        lastGpsLog = now;
        appendGpsRecord();
    }
    if (lastWifiScan == 0 || now - lastWifiScan >= WIFI_SCAN_INTERVAL_SECONDS * 1000UL) {
        scanNetworks();
        lastWifiScan = millis();
    }

    if (homeAvailable && WiFi.status() != WL_CONNECTED && strlen(HOME_AP_SSID) > 0) {
        connectHome();
        homeAvailable = false;
    }
    if (WiFi.status() == WL_CONNECTED) {
        startWebServer();
        webServer.handleClient();
        uploadPending();
    } else if (webRunning) {
        webServer.stop();
        webRunning = false;
    }

    updateLed(fix);
    delay(10);
}
