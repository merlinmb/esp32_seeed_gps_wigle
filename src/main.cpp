// Headless GPS + Wi-Fi (incl. Wi-Fi 6 / 802.11ax) wardriving logger for the
// Seeed XIAO ESP32-C6 with an M5Stack GPS unit. No display, no buttons.
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <TinyGPS++.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <set>
#include <sys/time.h>
#include <time.h>
#include <vector>
#include "config.h"

namespace {
constexpr char kWiglePath[] = "/wardrive.csv";
constexpr char kWifi6Path[] = "/wifi6.csv";
constexpr char kGpsPath[] = "/gps.jsonl";
constexpr char kWhitelistPath[] = "/whitelist.txt";
constexpr char kWigleHost[] = "api.wigle.net";
constexpr char kWigleUploadPath[] = "/api/v2/file/upload";
constexpr uint16_t kMaxScanResults = 64;
constexpr size_t kMaxExcludedSsids = 32;
constexpr uint32_t kMaxSettingSeconds = 3600;
constexpr time_t kMinValidTime = 1577836800;  // 2020-01-01
constexpr uint32_t kGpsAlternateBaud = GPS_BAUD == 9600 ? 115200 : 9600;
constexpr uint32_t kGpsBaudProbeIntervalMs = 4000;
constexpr size_t kSsidBufferLength = 33;

const char *const kExcludedSsids[] = EXCLUDED_SSIDS;

struct RuntimeSettings {
    String homeSsid = HOME_AP_SSID;
    String homePassword = HOME_AP_PASSWORD;
    String homeBssid = HOME_AP_BSSID;
    String wigleToken = WIGLE_BASIC_TOKEN;
    String gpsApiUrl = GPS_API_URL;
    String gpsApiFormat = GPS_API_FORMAT;
    String gpsApiBearerToken = GPS_API_BEARER_TOKEN;
    String mqttServer = MQTT_SERVER;
    uint16_t mqttPort = MQTT_PORT;
    String mqttUsername = MQTT_USERNAME;
    String mqttPassword = MQTT_PASSWORD;
    String mqttDeviceName = MQTT_DEVICE_NAME;
    uint32_t gpsLogIntervalSeconds = GPS_LOG_INTERVAL_SECONDS;
    uint32_t wifiScanIntervalSeconds = WIFI_SCAN_INTERVAL_SECONDS;
    uint32_t homeConnectTimeoutSeconds = HOME_CONNECT_TIMEOUT_SECONDS;
    uint32_t uploadRetrySeconds = UPLOAD_RETRY_SECONDS;
    std::vector<String> excludedSsids;
};

struct WifiApSnapshot {
    char ssid[kSsidBufferLength];
    bool hasCoordinates;
    double latitude;
    double longitude;
};

HardwareSerial gpsSerial(1);
TinyGPSPlus gps;
WebServer webServer(80);
Preferences preferences;
WiFiClient mqttNet;
PubSubClient mqttClient(mqttNet);
RuntimeSettings settings;
WifiApSnapshot lastAccessPoints[kMaxScanResults] = {};
uint16_t lastAccessPointCount = 0;

uint32_t lastGpsLog = 0;
uint32_t lastWifiScan = 0;
uint32_t lastUploadAttempt = 0;
uint32_t lastGpsClockSync = 0;
uint32_t gpsBaudStartedAt = 0;
uint32_t gpsBaudChecksumBaseline = 0;
uint32_t lastScanFlash = 0;
uint32_t gpsRecords = 0;
uint32_t wifiRecords = 0;
uint32_t wifi6Records = 0;
uint32_t lastScanTotal = 0;
uint32_t lastScanWifi6 = 0;
uint32_t activeGpsBaud = GPS_BAUD;
bool homeAvailable = false;
bool ntpStarted = false;
bool webRunning = false;
bool storageMounted = false;
bool storageOk = false;
bool gpsBaudConfirmed = false;
bool gpsSerialStarted = false;
bool otaStarted = false;
bool otaPasswordWarningShown = false;
bool lastAccessPointScanHadFix = false;
bool preferencesReady = false;
String webCsrfToken;
String lastAp;
String lastStatus = "Starting";

const char kWebPage[] = R"HTML(
<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>GPS Wi-Fi Scanner</title>
  <style>
    body { font: 16px system-ui, sans-serif; margin: 2rem auto; max-width: 900px; padding: 0 1rem; }
    h1 { font-size: 1.5rem; }
    table { border-collapse: collapse; width: 100%; }
    th, td { border-bottom: 1px solid #ccc; padding: .65rem; text-align: left; }
    th { position: sticky; top: 0; background: #f3f5f7; }
    #status { color: #555; }
    button { padding: .4rem .6rem; cursor: pointer; font-size: 14px; }
    button:hover { background: #e3e5e7; }
  </style>
</head>
<body>
  <h1>Wi-Fi access points</h1>
  <p id="status">Loading latest scan...</p>
  <table>
    <thead><tr><th>AP name</th><th>Latitude</th><th>Longitude</th><th>Action</th></tr></thead>
    <tbody id="access-points"></tbody>
  </table>
  <script>
    async function addToWhitelist(ssid) {
      try {
        const response = await fetch('/api/whitelist', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ ssid: ssid })
        });
        if (!response.ok) throw new Error(`HTTP ${response.status}`);
        alert(`Added "${ssid}" to whitelist`);
        refreshAccessPoints();
      } catch (error) {
        alert(`Failed to add to whitelist: ${error.message}`);
      }
    }
    async function refreshAccessPoints() {
      const status = document.getElementById('status');
      try {
        const response = await fetch('/api/access-points', { cache: 'no-store' });
        if (!response.ok) throw new Error(`HTTP ${response.status}`);
        const data = await response.json();
        const body = document.getElementById('access-points');
        body.replaceChildren();
        const seenSsids = new Set();
        let displayedCount = 0;
        for (const ap of data.access_points) {
          const ssid = ap.ssid || '(hidden network)';
          if (seenSsids.has(ssid)) continue;
          seenSsids.add(ssid);
          displayedCount++;
          const row = document.createElement('tr');
          const cells = [
            ssid,
            ap.latitude === null ? 'No GPS fix' : Number(ap.latitude).toFixed(6),
            ap.longitude === null ? 'No GPS fix' : Number(ap.longitude).toFixed(6)
          ];
          for (const value of cells) {
            const cell = document.createElement('td');
            cell.textContent = value;
            row.appendChild(cell);
          }
          const actionCell = document.createElement('td');
          const btn = document.createElement('button');
          btn.textContent = '+';
          btn.title = 'Add to whitelist';
          btn.onclick = () => addToWhitelist(ap.ssid || '');
          actionCell.appendChild(btn);
          row.appendChild(actionCell);
          body.appendChild(row);
        }
        status.textContent = `${displayedCount} unique APs in the latest scan (${data.access_points.length} total detections)` +
          (data.gps_fix ? ' (GPS fix available).' : ' (no GPS fix at scan time).');
      } catch (error) {
        status.textContent = `Could not load scan: ${error.message}`;
      }
    }
    refreshAccessPoints();
    setInterval(refreshAccessPoints, 5000);
  </script>
</body>
</html>
)HTML";

// ---------- Status LED (only user feedback) ----------
void setLed(bool on) {
    digitalWrite(STATUS_LED_PIN, (on != (bool)STATUS_LED_ACTIVE_LOW) ? HIGH : LOW);
}

void beginGpsAtBaud(uint32_t baud) {
    if (gpsSerialStarted) gpsSerial.end();
    gpsSerial.begin(baud, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    gpsSerialStarted = true;
    activeGpsBaud = baud;
    gpsBaudStartedAt = millis();
    gpsBaudChecksumBaseline = gps.passedChecksum();
    Serial.printf("GPS UART listening at %lu baud\n", (unsigned long)baud);
}

void processGpsInput() {
    while (gpsSerial.available()) gps.encode(gpsSerial.read());

    if (gpsBaudConfirmed) return;
    if (gps.passedChecksum() > gpsBaudChecksumBaseline) {
        gpsBaudConfirmed = true;
        Serial.printf("GPS NMEA detected at %lu baud\n", (unsigned long)activeGpsBaud);
        return;
    }
    if (millis() - gpsBaudStartedAt >= kGpsBaudProbeIntervalMs) {
        beginGpsAtBaud(activeGpsBaud == GPS_BAUD ? kGpsAlternateBaud : GPS_BAUD);
    }
}

const char *wifiStatusName(wl_status_t status) {
    switch (status) {
        case WL_IDLE_STATUS: return "idle";
        case WL_NO_SSID_AVAIL: return "SSID unavailable";
        case WL_SCAN_COMPLETED: return "scan complete";
        case WL_CONNECTED: return "connected";
        case WL_CONNECT_FAILED: return "connect failed";
        case WL_CONNECTION_LOST: return "connection lost";
        case WL_DISCONNECTED: return "disconnected";
        default: return "unknown";
    }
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

time_t utcToEpoch(int year, int month, int day, int hour, int minute, int second) {
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yearOfEra = year - era * 400;
    const int adjustedMonth = month + (month > 2 ? -3 : 9);
    const unsigned dayOfYear = (153 * adjustedMonth + 2) / 5 + day - 1;
    const unsigned dayOfEra =
        yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    const int64_t days = (int64_t)era * 146097 + dayOfEra - 719468;
    return (time_t)(days * 86400 + hour * 3600 + minute * 60 + second);
}

void syncClockFromGps() {
    if (!gps.date.isValid() || !gps.time.isValid() || gps.time.age() > 2000 ||
        gps.date.year() < 2020) return;
    if (lastGpsClockSync != 0 && millis() - lastGpsClockSync < 60000) return;
    lastGpsClockSync = millis();

    struct timeval tv = {};
    tv.tv_sec = utcToEpoch(gps.date.year(), gps.date.month(), gps.date.day(),
                           gps.time.hour(), gps.time.minute(), gps.time.second());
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

bool isWhitelistedSsid(const String &ssid) {
    if (!LittleFS.exists(kWhitelistPath)) return false;
    File file = LittleFS.open(kWhitelistPath, FILE_READ);
    if (!file) return false;
    while (file.available()) {
        String line = file.readStringUntil('\n');
        line.trim();
        if (line == ssid) {
            file.close();
            return true;
        }
    }
    file.close();
    return false;
}

void addToWhitelist(const String &ssid) {
    String trimmedSsid = ssid;
    trimmedSsid.trim();
    if (trimmedSsid.length() == 0 || isWhitelistedSsid(trimmedSsid)) return;
    File file = LittleFS.open(kWhitelistPath, FILE_APPEND);
    if (file) {
        file.println(trimmedSsid);
        file.close();
        Serial.printf("Added '%s' to whitelist\n", trimmedSsid.c_str());
    }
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

    // Read existing SSIDs to avoid duplicates
    std::set<String> existingSsids;
    if (wigle.size() > 0) {
        wigle.seek(0);
        String headerLine = wigle.readStringUntil('\n');
        while (wigle.available()) {
            String line = wigle.readStringUntil('\n');
            line.trim();
            if (line.length() == 0) continue;
            int firstComma = line.indexOf(',');
            if (firstComma > 0) {
                int secondComma = line.indexOf(',', firstComma + 1);
                if (secondComma > firstComma) {
                    String ssidPart = line.substring(firstComma + 1, secondComma);
                    if (ssidPart.startsWith("\"") && ssidPart.endsWith("\"")) {
                        ssidPart = ssidPart.substring(1, ssidPart.length() - 1);
                    }
                    existingSsids.insert(ssidPart);
                }
            }
        }
        wigle.seek(wigle.size());
    }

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
        if (existingSsids.find(ssid) != existingSsids.end()) continue;
        const int channel = ap.primary;
        const int frequency = 2407 + channel * 5;
        const String mac = bssidString(ap.bssid);
        wigle.printf("%s,\"%s\",[%s],%s,%d,%d,%d,%.6f,%.6f,%.2f,%.2f,,,WIFI\n",
                     mac.c_str(), csvEscape(ssid).c_str(), authMode(ap.authmode),
                     timestamp.c_str(), channel, frequency, ap.rssi,
                     gps.location.lat(), gps.location.lng(), alt, acc);
        ++wifiRecords;
        existingSsids.insert(ssid);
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
    const esp_err_t scanResult = esp_wifi_scan_start(&cfg, true);
    if (scanResult != ESP_OK) {
        Serial.printf("Wi-Fi scan start failed (ESP error %d)\n", (int)scanResult);
        lastStatus = "Scan failed";
        return;
    }
    uint16_t count = kMaxScanResults;
    wifi_ap_record_t *aps =
        (wifi_ap_record_t *)calloc(kMaxScanResults, sizeof(wifi_ap_record_t));
    if (!aps) {
        Serial.println("Wi-Fi scan result allocation failed");
        return;
    }
    const esp_err_t recordsResult = esp_wifi_scan_get_ap_records(&count, aps);
    if (recordsResult != ESP_OK) {
        Serial.printf("Wi-Fi scan results unavailable (ESP error %d)\n", (int)recordsResult);
        count = 0;
    }
    // Drain anything beyond the buffer so the driver releases its memory.
    esp_wifi_clear_ap_list();

    homeAvailable = false;
    int homeRssi = 0;
    uint32_t wifi6Count = 0;
    const bool scanHasFix = hasValidFix();
    const double latitude = scanHasFix ? gps.location.lat() : 0.0;
    const double longitude = scanHasFix ? gps.location.lng() : 0.0;
    lastAccessPointCount = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (isHomeNetwork(aps[i])) {
            homeAvailable = true;
            homeRssi = aps[i].rssi;
        }
        if (aps[i].phy_11ax) ++wifi6Count;
        const String ssid = String((const char *)aps[i].ssid);
        if (!isHomeNetwork(aps[i]) && !isExcludedSsid(ssid)) {
            WifiApSnapshot &snapshot = lastAccessPoints[lastAccessPointCount++];
            memcpy(snapshot.ssid, aps[i].ssid, sizeof(snapshot.ssid));
            snapshot.ssid[sizeof(snapshot.ssid) - 1] = '\0';
            snapshot.hasCoordinates = scanHasFix;
            snapshot.latitude = latitude;
            snapshot.longitude = longitude;
        }
    }
    lastAccessPointScanHadFix = scanHasFix;
    lastScanTotal = count;
    lastScanWifi6 = wifi6Count;
    Serial.printf("Wi-Fi scan: %u APs, %u Wi-Fi 6; home AP %s",
                  count, wifi6Count, homeAvailable ? "detected" : "not detected");
    if (homeAvailable) Serial.printf(" (RSSI %d dBm)", homeRssi);
    Serial.printf("; GPS fix %s\n", scanHasFix ? "valid" : "unavailable");

    if (count > 0 && scanHasFix && storageOk) {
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
    const uint32_t startedAt = millis();
    Serial.printf("Connecting to configured home AP (timeout %lu s)\n",
                  (unsigned long)HOME_CONNECT_TIMEOUT_SECONDS);
    WiFi.begin(HOME_AP_SSID, HOME_AP_PASSWORD);
    const uint32_t deadline = startedAt + HOME_CONNECT_TIMEOUT_SECONDS * 1000UL;
    uint32_t lastProgressLog = startedAt;
    while (WiFi.status() != WL_CONNECTED && millis() < deadline) {
        processGpsInput();
        updateLed(hasValidFix());
        if (millis() - lastProgressLog >= 2000) {
            const wl_status_t status = WiFi.status();
            Serial.printf("Wi-Fi connection pending: %s (%d)\n",
                          wifiStatusName(status), (int)status);
            lastProgressLog = millis();
        }
        delay(50);
    }
    if (WiFi.status() != WL_CONNECTED) {
        const wl_status_t status = WiFi.status();
        Serial.printf("Home Wi-Fi connection failed after %lu s: %s (%d)\n",
                      (unsigned long)((millis() - startedAt) / 1000),
                      wifiStatusName(status), (int)status);
        WiFi.disconnect(false);
        return false;
    }
    const String ip = WiFi.localIP().toString();
    const String gateway = WiFi.gatewayIP().toString();
    Serial.printf("Home Wi-Fi connected: IP=%s, gateway=%s, RSSI=%d dBm\n",
                  ip.c_str(), gateway.c_str(), WiFi.RSSI());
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
void handleAccessPoints() {
    JsonDocument doc;
    doc["gps_fix"] = lastAccessPointScanHadFix;
    JsonArray accessPoints = doc["access_points"].to<JsonArray>();
    for (uint16_t i = 0; i < lastAccessPointCount; ++i) {
        const WifiApSnapshot &ap = lastAccessPoints[i];
        JsonObject entry = accessPoints.add<JsonObject>();
        entry["ssid"] = ap.ssid;
        if (ap.hasCoordinates) {
            entry["latitude"] = ap.latitude;
            entry["longitude"] = ap.longitude;
        } else {
            entry["latitude"] = nullptr;
            entry["longitude"] = nullptr;
        }
    }
    String payload;
    serializeJson(doc, payload);
    webServer.send(200, "application/json", payload);
}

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

void handleWhitelist() {
    if (webServer.method() == HTTP_POST) {
        if (!webServer.hasArg("plain")) {
            webServer.send(400, "application/json", "{\"error\":\"No body\"}");
            return;
        }
        JsonDocument doc;
        deserializeJson(doc, webServer.arg("plain"));
        String ssid = doc["ssid"].as<String>();
        ssid.trim();
        if (ssid.length() == 0) {
            webServer.send(400, "application/json", "{\"error\":\"No SSID\"}");
            return;
        }
        addToWhitelist(ssid);
        webServer.send(200, "application/json", "{\"success\":true}");
    } else {
        webServer.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    }
}

void startWebServer() {
    if (webRunning) return;
    webServer.on("/", HTTP_GET, []() { webServer.send(200, "text/html", kWebPage); });
    webServer.on("/api/stats", HTTP_GET, handleStats);
    webServer.on("/api/access-points", HTTP_GET, handleAccessPoints);
    webServer.on("/api/whitelist", HTTP_POST, handleWhitelist);
    webServer.on("/wardrive.csv", HTTP_GET, []() { sendFile(kWiglePath); });
    webServer.on("/wifi6.csv", HTTP_GET, []() { sendFile(kWifi6Path); });
    webServer.begin();
    webRunning = true;
    Serial.printf("Web server listening at http://%s/\n", WiFi.localIP().toString().c_str());
}

void startOtaIfConfigured() {
    if (otaStarted || WiFi.status() != WL_CONNECTED) return;
    if (strlen(OTA_PASSWORD) < 8) {
        if (!otaPasswordWarningShown) {
            Serial.println("OTA disabled: configure OTA_PASSWORD (at least 8 characters)");
            otaPasswordWarningShown = true;
        }
        return;
    }

    ArduinoOTA.setHostname(OTA_HOSTNAME);
    ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([]() {
        lastStatus = "OTA update in progress";
        Serial.println("OTA update started");
    });
    ArduinoOTA.onEnd([]() {
        lastStatus = "OTA update complete";
        Serial.println("\nOTA update complete");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        if (total > 0) {
            Serial.printf("OTA progress: %u%%\r", (progress * 100U) / total);
        }
    });
    ArduinoOTA.onError([](ota_error_t error) {
        lastStatus = String("OTA update failed: ") + (unsigned int)error;
        Serial.printf("\nOTA update failed: %u\n", (unsigned int)error);
    });
    ArduinoOTA.begin();
    otaStarted = true;
    Serial.printf("OTA ready at %s.local:3232\n", OTA_HOSTNAME);
}

void serviceOta() {
    if (WiFi.status() != WL_CONNECTED) {
        if (otaStarted) {
            ArduinoOTA.end();
            otaStarted = false;
        }
        return;
    }
    startOtaIfConfigured();
    if (otaStarted) ArduinoOTA.handle();
}
}  // namespace

void setup() {
    pinMode(STATUS_LED_PIN, OUTPUT);
    setLed(true);
    Serial.begin(115200);
    delay(150);
    Serial.printf("Home Wi-Fi SSID configured: %s\n",
                  strlen(HOME_AP_SSID) > 0 ? "yes" : "no");
    beginGpsAtBaud(GPS_BAUD);
    storageMounted = LittleFS.begin(true);
    storageOk = storageMounted;

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);
    // Explicitly enable 802.11b/g/n/ax so Wi-Fi 6 APs are fully scanned.
    const esp_err_t protocolResult =
        esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                               WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AX);
    if (protocolResult != ESP_OK) {
        Serial.printf("Could not enable all Wi-Fi protocols (ESP error %d)\n",
                      (int)protocolResult);
    }
    delay(100);
    Serial.println("XIAO ESP32-C6 GPS/Wigle logger booted");
}

void loop() {
    static bool wasConnected = false;
    processGpsInput();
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
        Serial.println("Matching home AP found; starting Wi-Fi connection");
        connectHome();
        homeAvailable = false;
    }
    if (WiFi.status() == WL_CONNECTED) {
        wasConnected = true;
        startWebServer();
        serviceOta();
        webServer.handleClient();
        uploadPending();
    } else if (webRunning) {
        if (wasConnected) Serial.println("Home Wi-Fi disconnected; web/OTA services stopped");
        wasConnected = false;
        webServer.stop();
        webRunning = false;
    } else if (wasConnected) {
        Serial.println("Home Wi-Fi disconnected; OTA service stopped");
        wasConnected = false;
    }

    updateLed(fix);
    delay(10);
}
