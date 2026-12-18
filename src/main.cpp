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
#include <algorithm>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <sys/time.h>
#include <time.h>
#include <vector>
#include "config.h"
#include "FindMyBeacon.h"

#ifndef GPS_INGEST_TOKEN
#ifdef GPS_API_BEARER_TOKEN
#define GPS_INGEST_TOKEN GPS_API_BEARER_TOKEN
#else
#define GPS_INGEST_TOKEN ""
#endif
#endif

namespace {
constexpr char kWiglePath[] = "/wardrive.csv";
constexpr char kWifi6Path[] = "/wifi6.csv";
constexpr char kGpsPath[] = "/gps.jsonl";
// AP sightings for the GPS server; deduplicated by BSSID until uploaded.
constexpr char kServerWifiPath[] = "/wifi.jsonl";
constexpr size_t kMaxServerWifiLogBytes = 192 * 1024;
constexpr size_t kUploadBatchRecords = 100;
constexpr size_t kUploadBatchBytes = 24 * 1024;
constexpr char kWhitelistPath[] = "/whitelist.txt";
constexpr char kGpsUrlMigrationKey[] = "gps_url_v1";
constexpr char kLegacyGpsApiUrl[] = "https://gps.mgbeets.com";
constexpr char kGpsApiUrl[] = "https://gps.mgbeets.com/ingest/gps";
constexpr char kWigleHost[] = "api.wigle.net";
constexpr char kWigleUploadPath[] = "/api/v2/file/upload";
// WiGLE queues every file as a job, so send at most one per hour.
constexpr uint32_t kWigleUploadIntervalMs = 60UL * 60UL * 1000UL;
// Uploaded BSSIDs stay remembered so a parked device does not resend its
// neighbours; past this count they are dropped after an upload to bound RAM.
constexpr size_t kMaxRememberedBssids = 4000;
constexpr uint16_t kMaxScanResults = 64;
constexpr size_t kMaxExcludedSsids = 32;
constexpr uint32_t kMaxSettingSeconds = 3600;
constexpr double kMinGpsMovementMeters = 50.0;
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
// Sorted BSSIDs already logged for WiGLE and in the pending server AP log.
std::vector<uint64_t> wigleBssids;
std::vector<uint64_t> serverBssids;
WifiApSnapshot lastAccessPoints[kMaxScanResults] = {};
uint16_t lastAccessPointCount = 0;

uint32_t lastGpsLogCheck = 0;
uint32_t lastWifiScan = 0;
uint32_t lastUploadAttempt = 0;
uint32_t lastWigleUpload = 0;  // 0 = none since boot
uint32_t lastGpsClockSync = 0;
uint32_t gpsBaudStartedAt = 0;
uint32_t gpsBaudChecksumBaseline = 0;
uint32_t lastScanFlash = 0;
uint32_t gpsRecords = 0;
uint32_t wifiRecords = 0;
uint32_t wifi6Records = 0;
uint32_t serverWifiRecords = 0;
uint32_t lastScanTotal = 0;
uint32_t lastScanWifi6 = 0;
double lastGpsLogLatitude = 0.0;
double lastGpsLogLongitude = 0.0;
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
bool hasLastGpsLogLocation = false;
String webCsrfToken;
String lastAp;
String lastStatus = "Starting";

const char kWebPage[] PROGMEM = R"HTML(
<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="color-scheme" content="dark"><title>XIAO GPS Wi-Fi Console</title>
<style>
:root{color-scheme:dark;--bg:#090e18;--panel:#111a29;--line:#25354c;--muted:#91a4bc;--text:#eaf2ff;--cyan:#51e2d0;--blue:#69a8ff;--green:#73e0a1;--red:#ff8c8c}
*{box-sizing:border-box}body{margin:0;background:radial-gradient(ellipse at 85% 0%,#17354b 0,transparent 36%),var(--bg);color:var(--text);font:15px/1.5 system-ui,-apple-system,Segoe UI,sans-serif}
.wrap{width:min(1080px,100% - 32px);margin:32px auto 48px}.top{display:flex;align-items:center;justify-content:space-between;gap:16px;margin-bottom:24px}
.brand{display:flex;align-items:center;gap:14px}.logo{width:46px;height:46px;border-radius:14px;display:grid;place-items:center;background:linear-gradient(135deg,var(--cyan),var(--blue));color:#08121b;font-weight:900;letter-spacing:-1px}
h1{font-size:clamp(23px,4vw,32px);letter-spacing:-.7px;margin:0}.sub,.hint{color:var(--muted);font-size:13px}.online{border:1px solid #285949;background:#10271f;color:var(--green);padding:7px 12px;border-radius:99px;font-size:12px;white-space:nowrap}
.grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px;margin:18px 0 24px}.card,.section{background:linear-gradient(145deg,#141f31,var(--panel));border:1px solid var(--line);border-radius:16px}
.card{padding:16px;min-height:108px}.label{color:var(--muted);font-size:12px;text-transform:uppercase;letter-spacing:1px}.value{font-size:21px;font-weight:700;overflow-wrap:anywhere;margin-top:8px}.value.small{font-size:16px}
.section{padding:22px;margin-top:16px}.section h2{font-size:17px;margin:0 0 16px}.fields{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:14px}
.table-wrap{overflow-x:auto}table{width:100%;border-collapse:collapse;text-align:left}th,td{padding:10px 12px;border-bottom:1px solid var(--line);overflow-wrap:anywhere}th{color:var(--muted);font-size:12px;text-transform:uppercase;letter-spacing:.7px}td{font-variant-numeric:tabular-nums}tbody tr:last-child td{border-bottom:0}
.ap-add{width:34px;height:34px;padding:0;border:1px solid var(--line);border-radius:8px;background:#1a293d;color:var(--cyan);font-size:20px;line-height:1;cursor:pointer}.ap-add:disabled{opacity:.6;cursor:default}
label{display:block;color:#cad7e8;font-size:13px}input,select,textarea{width:100%;margin-top:6px;border:1px solid #344760;border-radius:9px;background:#0b1320;color:var(--text);padding:10px 11px;font:inherit;outline:none}
input:focus,select:focus,textarea:focus{border-color:var(--cyan);box-shadow:0 0 0 3px #51e2d022}textarea{resize:vertical;min-height:116px;font-family:ui-monospace,SFMono-Regular,Consolas,monospace}
.hint{margin-top:5px}.secret{display:flex;align-items:center;gap:7px;margin-top:7px;font-size:12px;color:var(--muted)}.secret input{width:auto;margin:0}
.actions{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-top:20px}.button{border:0;border-radius:10px;background:linear-gradient(110deg,var(--cyan),var(--blue));color:#06121b;font-weight:800;padding:12px 18px;font:inherit;cursor:pointer}
.links{display:flex;gap:12px;flex-wrap:wrap;margin-top:14px}.links a{color:var(--cyan)}.foot{color:var(--muted);font-size:12px;margin-top:16px}.foot strong{color:#d6e5f8}
@media(max-width:720px){.grid{grid-template-columns:repeat(2,minmax(0,1fr))}.wrap{margin-top:20px}}
@media(max-width:500px){.grid,.fields{grid-template-columns:1fr}.top{align-items:flex-start}.online{font-size:11px}}
</style></head><body><main class="wrap">
<header class="top"><div class="brand"><div class="logo">C6</div><div><h1>XIAO GPS Wi-Fi</h1><div class="sub">ESP32-C6 field console · <span id="deviceStatus">Starting</span></div></div></div><div id="statsStatus" class="online">● CONNECTING</div></header>
<section class="grid">
<article class="card"><div class="label">GPS status</div><div id="gpsFix" class="value">--</div><div class="hint"><span id="satellites">0</span> satellites · <span id="gpsLocation">Waiting for fix</span></div></article>
<article class="card"><div class="label">Wi-Fi records</div><div id="wifiRecords" class="value">0</div><div class="hint">Since boot · <span id="wifi6Records">0</span> Wi-Fi 6</div></article>
<article class="card"><div class="label">GPS records</div><div id="gpsRecords" class="value">0</div><div class="hint">Since boot</div></article>
<article class="card"><div class="label">Most recent AP</div><div id="lastAp" class="value small">-</div><div class="hint"><span id="scanSummary">Waiting for scan</span></div></article>
<article class="card"><div class="label">Device address</div><div id="ipAddress" class="value small">-</div><div class="hint">Home network</div></article>
<article class="card"><div class="label">Uptime / storage</div><div id="uptime" class="value small">-</div><div class="hint"><span id="freeStorage">-</span> free</div></article>
</section>
<section class="section"><h2>Latest Wi-Fi scan</h2><div class="table-wrap"><table><thead><tr><th>AP name</th><th>GPS coordinates</th><th>Never log</th></tr></thead><tbody id="accessPoints"><tr><td colspan="3" class="hint">Waiting for scan data</td></tr></tbody></table></div><div class="links"><a href="/wardrive.csv">Download WiGLE CSV</a><a href="/wifi6.csv">Download Wi-Fi 6 CSV</a></div></section>
<form method="post" action="/save">
<input type="hidden" name="csrf" value="{{CSRF}}">
<section class="section"><h2>Home network</h2><div class="fields">
<label>Home AP name<input name="home_ssid" maxlength="32" required value="{{HOME_SSID}}"></label>
<label>Home AP password<input name="home_pass" type="password" maxlength="63" autocomplete="new-password" placeholder="Leave blank to keep current"></label>
<label class="secret"><input type="checkbox" name="clear_home_pass" value="1"> Clear saved home password</label>
<label>Optional AP BSSID<input name="home_bssid" maxlength="17" value="{{HOME_BSSID}}" placeholder="00:11:22:33:44:55"></label>
</div></section>
<section class="section"><h2>Upload destinations</h2><div class="fields">
<label>WiGLE basic token<input name="wigle_token" type="password" maxlength="512" autocomplete="new-password" placeholder="Leave blank to keep current"></label>
<label>GPS endpoint URL<input name="gps_url" maxlength="512" value="{{GPS_URL}}" placeholder="Empty disables GPS uploads"></label>
<label>GPS payload format<select name="gps_format"><option value="owntracks" {{FMT_OWNTRACKS}}>OwnTracks JSON Lines</option><option value="json" {{FMT_JSON}}>JSON array</option></select></label>
<label class="secret"><input type="checkbox" name="clear_wigle_token" value="1"> Clear saved WiGLE token</label>
<div class="hint">GPS uploads use the Bearer token configured as <code>GPS_INGEST_TOKEN</code> in config.h.</div>
</div></section>
<section class="section"><h2>MQTT configuration</h2><div class="fields">
<label>MQTT server address<input name="mqtt_server" maxlength="128" value="{{MQTT_SERVER}}"></label>
<label>MQTT port<input name="mqtt_port" type="number" min="1" max="65535" value="{{MQTT_PORT}}"></label>
<label>MQTT device name<input name="mqtt_device" maxlength="128" value="{{MQTT_DEVICE}}"></label>
<label>MQTT username<input name="mqtt_user" maxlength="128" value="{{MQTT_USER}}"></label>
<label>MQTT password<input name="mqtt_pass" type="password" maxlength="128" autocomplete="new-password" placeholder="Leave blank to keep current"></label>
<label class="secret"><input type="checkbox" name="clear_mqtt_pass" value="1"> Clear saved MQTT password</label>
<div class="hint">MQTT connects only on the home network. Leave the server empty to disable.</div>
</div></section>
<section class="section"><h2>Device behavior</h2><div class="fields">
<label>GPS log interval (seconds)<input name="gps_interval" type="number" min="1" max="3600" required value="{{GPS_INTERVAL}}"></label>
<label>Wi-Fi scan interval (seconds)<input name="wifi_interval" type="number" min="1" max="3600" required value="{{WIFI_INTERVAL}}"></label>
<label>Upload retry interval (seconds)<input name="upload_retry" type="number" min="1" max="3600" required value="{{UPLOAD_RETRY}}"></label>
<label>Home connect timeout (seconds)<input name="home_timeout" type="number" min="1" max="3600" required value="{{HOME_TIMEOUT}}"></label>
</div></section>
<section class="section"><h2>AP names to never log</h2><label>One exact SSID per line<textarea name="exclude_ssids" maxlength="1200" placeholder="Guest Wi-Fi&#10;Private network">{{EXCLUDED_SSIDS}}</textarea></label><div class="hint">Matching is case-sensitive. Up to 32 names; excluded APs are omitted from WiGLE and Wi-Fi 6 logs.</div></section>
<div class="actions"><button class="button" type="submit">Save settings &amp; restart</button><span class="hint">Settings are stored on the device.</span></div>
</form>
<p class="foot"><strong>Network access:</strong> Anyone on the home LAN can view stats and change settings. HTTP is unencrypted; keep this server on a trusted network.</p>
</main><script>
function renderAccessPoints(accessPoints){const body=document.getElementById('accessPoints');body.replaceChildren();const seen=new Set();let unique=0;for(const ap of accessPoints){const ssid=ap.ssid||'(hidden SSID)';if(seen.has(ssid))continue;seen.add(ssid);unique++;const row=body.insertRow();row.insertCell().textContent=ssid;row.insertCell().textContent=ap.has_location?`${Number(ap.latitude).toFixed(6)}, ${Number(ap.longitude).toFixed(6)}`:'No GPS fix at scan';const cell=row.insertCell();const button=document.createElement('button');button.type='button';button.className='ap-add';button.textContent=ap.excluded?'✓':'+';button.disabled=ap.excluded||!ap.ssid;button.title=ap.excluded?'Already on the never-log list':ap.ssid?'Add AP name to the never-log list':'Hidden AP has no name';button.setAttribute('aria-label',button.title);if(ap.ssid&&!ap.excluded)button.addEventListener('click',()=>addApToNeverLog(ap.ssid,button));cell.appendChild(button);}if(!unique){const row=body.insertRow();const cell=row.insertCell();cell.colSpan=3;cell.className='hint';cell.textContent='No access points found in the latest scan';}return unique;}
async function addApToNeverLog(ssid,button){button.disabled=true;try{const csrf=document.querySelector('input[name="csrf"]').value;const response=await fetch('/api/whitelist',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams({ssid,csrf})});const message=await response.text();if(!response.ok)throw new Error(message||'Could not add AP name');button.textContent='✓';button.title=message;button.setAttribute('aria-label',message);const list=document.querySelector('textarea[name="exclude_ssids"]');const names=list.value.split(/\r?\n/);if(!names.includes(ssid))list.value+=(list.value?'\n':'')+ssid;}catch(error){button.disabled=false;alert(error.message);}}
function formatDuration(seconds){const days=Math.floor(seconds/86400);const hours=Math.floor(seconds%86400/3600);const minutes=Math.floor(seconds%3600/60);return `${days} d ${String(hours).padStart(2,'0')}:${String(minutes).padStart(2,'0')}`;}
async function refreshStats(){try{const response=await fetch('/api/stats',{cache:'no-store'});if(!response.ok)throw new Error(`HTTP ${response.status}`);const stats=await response.json();document.getElementById('gpsFix').textContent=stats.gps_fix?'FIX':'NO FIX';document.getElementById('satellites').textContent=stats.satellites;document.getElementById('gpsLocation').textContent=stats.gps_fix?`${Number(stats.latitude).toFixed(5)}, ${Number(stats.longitude).toFixed(5)}`:'Waiting for fix';document.getElementById('wifiRecords').textContent=stats.wifi_records;document.getElementById('wifi6Records').textContent=stats.wifi6_records;document.getElementById('gpsRecords').textContent=stats.gps_records;document.getElementById('lastAp').textContent=stats.last_ap||'-';document.getElementById('deviceStatus').textContent=stats.status;document.getElementById('ipAddress').textContent=stats.ip;document.getElementById('uptime').textContent=formatDuration(stats.uptime_s);document.getElementById('freeStorage').textContent=`${(stats.free_bytes/1024).toFixed(0)} KB`;const unique=renderAccessPoints(stats.access_points||[]);document.getElementById('scanSummary').textContent=`${unique} unique · ${stats.last_scan_aps} detections · ${stats.last_scan_wifi6} Wi-Fi 6`;document.getElementById('statsStatus').textContent='● LIVE';}catch(error){document.getElementById('statsStatus').textContent='● OFFLINE';}}
refreshStats();setInterval(refreshStats,5000);
</script></body></html>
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

// WiGLE CSV FirstSeen: "YYYY-MM-DD hh:mm:ss", UTC.
String wigleTime() {
    if (!clockValid()) return String(millis());
    const time_t now = time(nullptr);
    struct tm utc;
    gmtime_r(&now, &utc);
    char buffer[20];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &utc);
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

uint64_t bssidKey(const uint8_t *b) {
    uint64_t key = 0;
    for (int i = 0; i < 6; ++i) key = (key << 8) | b[i];
    return key;
}

// Parses "aa:bb:cc:dd:ee:ff" starting at offset.
bool parseBssidKey(const String &text, int offset, uint64_t &key) {
    if (offset < 0 || text.length() < static_cast<size_t>(offset) + 17) return false;
    uint8_t bytes[6];
    for (int i = 0; i < 6; ++i) {
        const int position = offset + i * 3;
        if (!isxdigit((unsigned char)text[position]) ||
            !isxdigit((unsigned char)text[position + 1]) ||
            (i < 5 && text[position + 2] != ':')) return false;
        const char hex[3] = {text[position], text[position + 1], '\0'};
        bytes[i] = (uint8_t)strtoul(hex, nullptr, 16);
    }
    key = bssidKey(bytes);
    return true;
}

bool bssidSeen(const std::vector<uint64_t> &seen, uint64_t key) {
    return std::binary_search(seen.begin(), seen.end(), key);
}

void rememberBssid(std::vector<uint64_t> &seen, uint64_t key) {
    const auto position = std::lower_bound(seen.begin(), seen.end(), key);
    if (position == seen.end() || *position != key) seen.insert(position, key);
}

// Rebuilds a dedup set from a pending log so reboots do not re-log APs.
// marker is the text that precedes the BSSID on each line ("" = line start).
void loadLoggedBssids(const char *path, const char *marker,
                      std::vector<uint64_t> &seen) {
    seen.clear();
    if (!LittleFS.exists(path)) return;
    File file = LittleFS.open(path, FILE_READ);
    if (!file) {
        Serial.printf("Could not read %s for AP deduplication\n", path);
        return;
    }
    const size_t markerLength = strlen(marker);
    while (file.available()) {
        const String line = file.readStringUntil('\n');
        const int found = markerLength == 0 ? 0 : line.indexOf(marker);
        uint64_t key;
        if (found >= 0 && parseBssidKey(line, found + markerLength, key))
            rememberBssid(seen, key);
    }
    file.close();
    Serial.printf("Loaded %u logged BSSIDs from %s\n", (unsigned)seen.size(), path);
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
    if (String((const char *)ap.ssid) != settings.homeSsid) return false;
    if (settings.homeBssid.length() == 0) return true;
    return bssidString(ap.bssid).equalsIgnoreCase(settings.homeBssid);
}

bool isExcludedSsid(const String &ssid) {
    for (const String &excluded : settings.excludedSsids)
        if (ssid == excluded) return true;
    return false;
}

String htmlEscape(const String &value) {
    String escaped;
    escaped.reserve(value.length() + 8);
    for (size_t i = 0; i < value.length(); ++i) {
        switch (value[i]) {
            case '&': escaped += F("&amp;"); break;
            case '<': escaped += F("&lt;"); break;
            case '>': escaped += F("&gt;"); break;
            case '"': escaped += F("&quot;"); break;
            case '\'': escaped += F("&#39;"); break;
            default: escaped += value[i]; break;
        }
    }
    return escaped;
}

bool parseExcludedSsids(const String &input, std::vector<String> &result,
                        String &error) {
    if (input.length() > 1200) {
        error = "The AP never-log list is too long.";
        return false;
    }
    result.clear();
    size_t start = 0;
    while (start <= input.length()) {
        const int newline = input.indexOf('\n', start);
        String ssid = newline < 0
            ? input.substring(start)
            : input.substring(start, static_cast<size_t>(newline));
        if (ssid.endsWith("\r")) ssid.remove(ssid.length() - 1);
        if (ssid.length() > 32) {
            error = "AP names must be at most 32 characters.";
            return false;
        }
        if (ssid.length() > 0) {
            bool duplicate = false;
            for (const String &existing : result)
                if (existing == ssid) duplicate = true;
            if (!duplicate) {
                if (result.size() >= kMaxExcludedSsids) {
                    error = "The AP never-log list is limited to 32 names.";
                    return false;
                }
                result.push_back(ssid);
            }
        }
        if (newline < 0) break;
        start = static_cast<size_t>(newline) + 1;
    }
    return true;
}

String serializeExcludedSsids(const std::vector<String> &ssids) {
    JsonDocument document;
    JsonArray list = document.to<JsonArray>();
    for (const String &ssid : ssids) list.add(ssid);
    String serialized;
    serializeJson(document, serialized);
    return serialized;
}

bool saveRuntimeSettings(const RuntimeSettings &candidate) {
    if (!preferencesReady) return false;
    const auto putString = [](const char *key, const String &value) {
        const size_t written = preferences.putString(key, value);
        const bool stored = (value.length() == 0 || written > 0) &&
                            preferences.isKey(key) &&
                            preferences.getString(key, "__missing__") == value;
        if (!stored) Serial.printf("Preferences write failed for %s\n", key);
        return stored;
    };
    bool saved = true;
    saved &= putString("home_ssid", candidate.homeSsid);
    saved &= putString("home_pass", candidate.homePassword);
    saved &= putString("home_bssid", candidate.homeBssid);
    saved &= putString("wigle_token", candidate.wigleToken);
    saved &= putString("gps_url", candidate.gpsApiUrl);
    saved &= putString("gps_format", candidate.gpsApiFormat);
    saved &= putString("mqtt_server", candidate.mqttServer);
    saved &= preferences.putUShort("mqtt_port", candidate.mqttPort) > 0;
    saved &= putString("mqtt_user", candidate.mqttUsername);
    saved &= putString("mqtt_pass", candidate.mqttPassword);
    saved &= putString("mqtt_device", candidate.mqttDeviceName);
    saved &= preferences.putUInt("gps_interval", candidate.gpsLogIntervalSeconds) > 0;
    saved &= preferences.putUInt("wifi_interval", candidate.wifiScanIntervalSeconds) > 0;
    saved &= preferences.putUInt("home_timeout", candidate.homeConnectTimeoutSeconds) > 0;
    saved &= preferences.putUInt("upload_retry", candidate.uploadRetrySeconds) > 0;
    saved &= putString("excluded",
                       serializeExcludedSsids(candidate.excludedSsids));
    return saved;
}

void loadLegacyNeverLogList() {
    if (!preferencesReady || !LittleFS.exists(kWhitelistPath)) return;
    File file = LittleFS.open(kWhitelistPath, FILE_READ);
    if (!file) {
        Serial.println("Could not read the existing AP never-log list");
        return;
    }
    bool changed = false;
    while (file.available()) {
        String ssid = file.readStringUntil('\n');
        if (ssid.endsWith("\r")) ssid.remove(ssid.length() - 1);
        if (ssid.length() == 0 || ssid.length() > 32 || isExcludedSsid(ssid)) continue;
        if (settings.excludedSsids.size() >= kMaxExcludedSsids) break;
        settings.excludedSsids.push_back(ssid);
        changed = true;
    }
    file.close();
    if (changed && !saveRuntimeSettings(settings)) {
        lastStatus = "Could not migrate AP never-log list";
        Serial.println("Could not migrate the existing AP never-log list to Preferences");
        return;
    }
    if (!LittleFS.remove(kWhitelistPath))
        Serial.println("Could not remove the migrated AP never-log list file");
}

void loadRuntimeSettings() {
    for (const char *ssid : kExcludedSsids) {
        bool duplicate = false;
        for (const String &existing : settings.excludedSsids)
            if (existing == ssid) duplicate = true;
        if (!duplicate && settings.excludedSsids.size() < kMaxExcludedSsids)
            settings.excludedSsids.push_back(ssid);
    }
    if (!preferences.begin("c6dashboard", false)) {
        lastStatus = "Settings storage unavailable";
        Serial.println("Runtime settings storage initialization failed");
        return;
    }
    preferencesReady = true;
    settings.homeSsid = preferences.getString("home_ssid", settings.homeSsid);
    settings.homePassword = preferences.getString("home_pass", settings.homePassword);
    settings.homeBssid = preferences.getString("home_bssid", settings.homeBssid);
    settings.wigleToken = preferences.getString("wigle_token", settings.wigleToken);
    settings.gpsApiUrl = preferences.getString("gps_url", settings.gpsApiUrl);
    settings.gpsApiFormat = preferences.getString("gps_format", settings.gpsApiFormat);
    settings.mqttServer = preferences.getString("mqtt_server", settings.mqttServer);
    settings.mqttPort = preferences.getUShort("mqtt_port", settings.mqttPort);
    settings.mqttUsername = preferences.getString("mqtt_user", settings.mqttUsername);
    settings.mqttPassword = preferences.getString("mqtt_pass", settings.mqttPassword);
    settings.mqttDeviceName = preferences.getString("mqtt_device", settings.mqttDeviceName);
    settings.gpsLogIntervalSeconds = preferences.getUInt("gps_interval", settings.gpsLogIntervalSeconds);
    settings.wifiScanIntervalSeconds = preferences.getUInt("wifi_interval", settings.wifiScanIntervalSeconds);
    settings.homeConnectTimeoutSeconds = preferences.getUInt("home_timeout", settings.homeConnectTimeoutSeconds);
    settings.uploadRetrySeconds = preferences.getUInt("upload_retry", settings.uploadRetrySeconds);

    if (preferences.isKey("gps_bearer") && !preferences.remove("gps_bearer"))
        Serial.println("Could not remove the previous GPS bearer token from Preferences");

    if (preferences.isKey("excluded")) {
        JsonDocument document;
        const String stored = preferences.getString("excluded", "[]");
        const DeserializationError error = deserializeJson(document, stored);
        if (error || !document.is<JsonArray>()) {
            lastStatus = "Saved AP never-log list is invalid";
            Serial.printf("Could not load AP never-log list: %s\n",
                          error ? error.c_str() : "expected JSON array");
        } else {
            settings.excludedSsids.clear();
            for (JsonVariantConst item : document.as<JsonArrayConst>()) {
                if (!item.is<const char *>()) continue;
                const String ssid = item.as<const char *>();
                if (ssid.length() == 0 || ssid.length() > 32 ||
                    settings.excludedSsids.size() >= kMaxExcludedSsids ||
                    isExcludedSsid(ssid)) continue;
                settings.excludedSsids.push_back(ssid);
            }
        }
    } else if (!saveRuntimeSettings(settings)) {
        lastStatus = "Could not initialize settings";
        Serial.println("Could not save default runtime settings");
    }
    if (!preferences.getBool(kGpsUrlMigrationKey, false)) {
        if (settings.gpsApiUrl.length() == 0) settings.gpsApiUrl = GPS_API_URL;
        if (!saveRuntimeSettings(settings)) {
            lastStatus = "Could not set default GPS server";
            Serial.println("Could not migrate the default GPS server setting");
        } else if (preferences.putBool(kGpsUrlMigrationKey, true) == 0) {
            lastStatus = "Could not save GPS server migration state";
            Serial.println("Could not save GPS server migration state");
        }
    }
    if (settings.gpsApiUrl == kLegacyGpsApiUrl ||
        settings.gpsApiUrl == String(kLegacyGpsApiUrl) + "/") {
        settings.gpsApiUrl = kGpsApiUrl;
        if (preferences.putString("gps_url", settings.gpsApiUrl) == 0) {
            lastStatus = "GPS endpoint migration failed";
            Serial.println("Could not save migrated GPS endpoint URL");
        } else {
            Serial.println("Migrated GPS endpoint to /ingest/gps");
        }
    }
    loadLegacyNeverLogList();
}

bool addToNeverLog(const String &ssid) {
    if (isExcludedSsid(ssid)) return true;
    if (settings.excludedSsids.size() >= kMaxExcludedSsids) return false;
    RuntimeSettings candidate = settings;
    candidate.excludedSsids.push_back(ssid);
    if (!saveRuntimeSettings(candidate)) return false;
    settings = candidate;
    return true;
}

bool storageHasRoom() {
    return LittleFS.totalBytes() - LittleFS.usedBytes() >= MIN_FREE_STORAGE_BYTES;
}

// ---------- Logging ----------
bool shouldLogGpsRecord() {
    if (!hasLastGpsLogLocation) return true;
    const double latitude = gps.location.lat();
    const double longitude = gps.location.lng();
    if (latitude == lastGpsLogLatitude && longitude == lastGpsLogLongitude)
        return false;
    const double distanceMeters = TinyGPSPlus::distanceBetween(
        lastGpsLogLatitude, lastGpsLogLongitude,
        latitude, longitude);
    return distanceMeters >= kMinGpsMovementMeters;
}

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
    const size_t serializedBytes = serializeJson(doc, file);
    const size_t lineEndingBytes = file.println();
    file.close();
    if (serializedBytes == 0 || lineEndingBytes == 0) {
        lastStatus = "GPS record write failed";
        return;
    }
    lastGpsLogLatitude = gps.location.lat();
    lastGpsLogLongitude = gps.location.lng();
    hasLastGpsLogLocation = true;
    ++gpsRecords;
}

void writeWigleHeader(File &file) {
    file.println("WigleWifi-1.6,appRelease=GPS-Wigle-C6,model=XIAO ESP32-C6,release=1.0,device=ESP32-C6,display=none,board=XIAO ESP32-C6,brand=Seeed,star=Sol,body=3,subBody=0");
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

// Returns a closed File when server AP logging is disabled or the log is full,
// so a server that rejects AP records cannot exhaust storage.
File openServerWifiLog() {
    if (settings.gpsApiUrl.length() == 0) return File();
    File file = LittleFS.open(kServerWifiPath, FILE_APPEND);
    if (!file) {
        Serial.println("Could not open wifi.jsonl; AP records for the server skipped");
        return File();
    }
    if (file.size() >= kMaxServerWifiLogBytes) {
        file.close();
        Serial.println("wifi.jsonl is full; AP records for the server paused until upload");
        return File();
    }
    return file;
}

bool appendServerWifiRecord(File &file, const wifi_ap_record_t &ap,
                            const String &mac, const String &timestamp,
                            uint32_t tst, double alt, double acc) {
    JsonDocument doc;
    doc["_type"] = "wifi";
    doc["tid"] = "C6";
    doc["tst"] = tst;
    doc["ts"] = timestamp;
    doc["bssid"] = mac;
    doc["ssid"] = (const char *)ap.ssid;
    doc["rssi"] = ap.rssi;
    doc["ch"] = ap.primary;
    doc["auth"] = authMode(ap.authmode);
    doc["lat"] = gps.location.lat();
    doc["lon"] = gps.location.lng();
    doc["alt"] = alt;
    doc["acc"] = acc;
    doc["ax"] = (bool)ap.phy_11ax;
    const size_t serializedBytes = serializeJson(doc, file);
    return serializedBytes > 0 && file.println() > 0;
}

void appendWifiRecords(const wifi_ap_record_t *aps, uint16_t count) {
    File wigle;

    File wifi6;
    if (WIFI6_LOG_ENABLED) {
        wifi6 = LittleFS.open(kWifi6Path, FILE_APPEND);
        if (wifi6 && wifi6.size() == 0) writeWifi6Header(wifi6);
    }
    File server = openServerWifiLog();

    const String timestamp = isoTime();
    const String wigleTimestamp = wigleTime();
    const uint32_t tst = unixTime();
    const double alt = gps.altitude.isValid() ? gps.altitude.meters() : 0.0;
    const double acc = gps.hdop.isValid() ? gps.hdop.hdop() : 0.0;
    uint32_t wigleAdded = 0;
    uint32_t serverAdded = 0;
    for (uint16_t i = 0; i < count; ++i) {
        const wifi_ap_record_t &ap = aps[i];
        const String ssid = String((const char *)ap.ssid);
        if (isHomeNetwork(ap) || isExcludedSsid(ssid)) continue;
        // Deduplicate by BSSID: one SSID is often broadcast by many APs.
        const uint64_t key = bssidKey(ap.bssid);
        const int channel = ap.primary;
        const int frequency = channel == 14 ? 2484 : 2407 + channel * 5;
        const String mac = bssidString(ap.bssid);
        if (!bssidSeen(wigleBssids, key)) {
            // Open only for a new AP so no header-only file is created.
            if (!wigle) {
                wigle = LittleFS.open(kWiglePath, FILE_APPEND);
                if (!wigle) {
                    lastStatus = "Wigle file open failed";
                    return;
                }
                if (wigle.size() == 0) writeWigleHeader(wigle);
            }
            const size_t written = wigle.printf(
                "%s,\"%s\",[%s],%s,%d,%d,%d,%.6f,%.6f,%.2f,%.2f,,,WIFI\n",
                mac.c_str(), csvEscape(ssid).c_str(), authMode(ap.authmode),
                wigleTimestamp.c_str(), channel, frequency, ap.rssi,
                gps.location.lat(), gps.location.lng(), alt, acc);
            if (written == 0) {
                lastStatus = "Wigle record write failed";
            } else {
                rememberBssid(wigleBssids, key);
                ++wifiRecords;
                ++wigleAdded;
                if (ap.phy_11ax && wifi6) {
                    wifi6.printf("%s,\"%s\",[%s],%s,%d,%d,%d,%.6f,%.6f,%.2f,%.2f,%u,%u,%s\n",
                                 mac.c_str(), csvEscape(ssid).c_str(), authMode(ap.authmode),
                                 wigleTimestamp.c_str(), channel, frequency, ap.rssi,
                                 gps.location.lat(), gps.location.lng(), alt, acc,
                                 (unsigned)ap.he_ap.bss_color,
                                 (unsigned)ap.he_ap.bss_color_disabled,
                                 phyString(ap).c_str());
                    ++wifi6Records;
                }
            }
        }
        if (server && !bssidSeen(serverBssids, key)) {
            if (appendServerWifiRecord(server, ap, mac, timestamp, tst, alt, acc)) {
                rememberBssid(serverBssids, key);
                ++serverWifiRecords;
                ++serverAdded;
            } else {
                lastStatus = "Server AP record write failed";
            }
        }
    }
    if (wigle) wigle.close();
    if (wifi6) wifi6.close();
    if (server) server.close();
    if (wigleAdded > 0 || serverAdded > 0)
        Serial.printf("Logged %lu new APs to WiGLE CSV, %lu to wifi.jsonl\n",
                      (unsigned long)wigleAdded, (unsigned long)serverAdded);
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
    lastAp = "";
    for (uint16_t i = 0; i < count; ++i) {
        if (isHomeNetwork(aps[i])) {
            homeAvailable = true;
            homeRssi = aps[i].rssi;
        }
        if (aps[i].phy_11ax) ++wifi6Count;
        const String ssid = String((const char *)aps[i].ssid);
        if (!isHomeNetwork(aps[i])) {
            lastAp = ssid.length() > 0 ? ssid : "(hidden SSID)";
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
                  (unsigned long)settings.homeConnectTimeoutSeconds);
    WiFi.begin(settings.homeSsid.c_str(), settings.homePassword.c_str());
    const uint32_t deadline =
        startedAt + settings.homeConnectTimeoutSeconds * 1000UL;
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
    if (settings.mqttServer.length() == 0 || settings.mqttDeviceName.length() == 0) return;
    if (WiFi.status() != WL_CONNECTED) return;
    if (mqttClient.connected()) {
        mqttClient.loop();
        return;
    }
    static uint32_t lastAttempt = 0;
    if (lastAttempt != 0 && millis() - lastAttempt < 15000) return;
    lastAttempt = millis();
    mqttClient.setServer(settings.mqttServer.c_str(), settings.mqttPort);
    char clientId[64];
    snprintf(clientId, sizeof(clientId), "esp32c6_%s_%06X",
             settings.mqttDeviceName.c_str(),
             (unsigned)(ESP.getEfuseMac() & 0xFFFFFF));
    const bool ok = settings.mqttUsername.length() > 0
        ? mqttClient.connect(clientId, settings.mqttUsername.c_str(),
                             settings.mqttPassword.c_str())
        : mqttClient.connect(clientId);
    if (ok) {
        const String topic = String("stat/") + settings.mqttDeviceName + "/init";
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
    doc["server_ap_records"] = serverWifiRecords;
    String payload;
    serializeJson(doc, payload);
    const String topic = String("stat/") + settings.mqttDeviceName + "/stats";
    mqttClient.publish(topic.c_str(), payload.c_str(), false);
}

// ---------- Uploads ----------
bool uploadWigle() {
    if (settings.wigleToken.length() == 0) {
        Serial.println("WiGLE upload skipped: no token configured");
        return true;
    }
    if (!LittleFS.exists(kWiglePath)) {
        Serial.println("WiGLE upload skipped: no wardrive.csv file");
        return true;
    }
    if (lastWigleUpload != 0 && millis() - lastWigleUpload < kWigleUploadIntervalMs) {
        Serial.println("WiGLE upload deferred: last one was under an hour ago");
        return true;
    }
    File file = LittleFS.open(kWiglePath, FILE_READ);
    if (!file) {
        Serial.println("WiGLE upload failed: could not open wardrive.csv");
        return false;
    }

    WiFiClientSecure client;
    client.setTimeout(15000);
    client.setInsecure();
    Serial.printf("WiGLE upload: connecting to %s:443; %u file bytes\n",
                  kWigleHost, (unsigned)file.size());
    const uint32_t startedAt = millis();
    if (!client.connect(kWigleHost, 443)) {
        Serial.printf("WiGLE upload failed: TLS connection failed after %lu ms\n",
                      (unsigned long)(millis() - startedAt));
        file.close();
        return false;
    }
    Serial.printf("WiGLE upload: TLS connected in %lu ms\n",
                  (unsigned long)(millis() - startedAt));
    // Counts even if the response is lost: WiGLE may already have the file.
    lastWigleUpload = millis();
    const String boundary = String("GPSC6") + String(esp_random(), HEX);
    const String prefix = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"wardrive.csv\"\r\nContent-Type: text/csv\r\n\r\n";
    const String suffix = "\r\n--" + boundary + "--\r\n";
    client.printf("POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Basic %s\r\nUser-Agent: GPS-Wigle-C6/1.0\r\nContent-Type: multipart/form-data; boundary=%s\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                  kWigleUploadPath, kWigleHost, settings.wigleToken.c_str(), boundary.c_str(),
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
    String responsePreview = response;
    if (responsePreview.length() > 256) responsePreview = responsePreview.substring(0, 256);
    responsePreview.replace('\r', ' ');
    responsePreview.replace('\n', ' ');
    Serial.printf("WiGLE upload: received %u response bytes: %s\n",
                  (unsigned)response.length(), responsePreview.c_str());
    if (response.indexOf("\"success\":true") < 0 && response.indexOf(" 200 ") < 0) {
        Serial.println("WiGLE upload failed: server response did not confirm success");
        return false;
    }
    if (!LittleFS.remove(kWiglePath)) {
        Serial.println("WiGLE upload succeeded but wardrive.csv could not be removed");
        return false;
    }
    if (wigleBssids.size() > kMaxRememberedBssids) wigleBssids.clear();
    Serial.println("WiGLE upload succeeded; wardrive.csv removed");
    return true;
}

bool postRecords(const String &body, bool asJson, const char *label,
                 size_t records) {
    WiFiClientSecure secure;
    secure.setInsecure();
    WiFiClient plain;
    HTTPClient http;
    const String url = settings.gpsApiUrl;
    const bool isHttps = url.startsWith("https");
    http.setConnectTimeout(15000);
    http.setTimeout(15000);
    const uint32_t startedAt = millis();
    const bool begun = isHttps ? http.begin(secure, url) : http.begin(plain, url);
    if (!begun) {
        Serial.printf("%s upload failed: HTTPClient could not parse the endpoint URL\n", label);
        return false;
    }
    http.addHeader("Content-Type", asJson ? "application/json" : "application/jsonl");
    if (strlen(GPS_INGEST_TOKEN) > 0)
        http.addHeader("Authorization", String("Bearer ") + GPS_INGEST_TOKEN);
    const int code = http.POST(body);
    String response = code > 0 ? http.getString() : http.errorToString(code);
    http.end();
    if (response.length() > 160) response = response.substring(0, 160);
    response.replace('\r', ' ');
    response.replace('\n', ' ');
    Serial.printf("%s upload: %u records, %u bytes -> HTTP %d after %lu ms: %s\n",
                  label, (unsigned)records, (unsigned)body.length(), code,
                  (unsigned long)(millis() - startedAt), response.c_str());
    return code >= 200 && code < 300;
}

// Uploads a JSON Lines log in batches so neither device RAM nor the server's
// request limits bound the file size. The file is removed only after every
// batch succeeds; the server deduplicates batches that are sent again.
bool uploadJsonlFile(const char *path, const char *label) {
    if (settings.gpsApiUrl.length() == 0) {
        Serial.printf("%s upload skipped: no endpoint URL configured\n", label);
        return true;
    }
    if (!LittleFS.exists(path)) {
        Serial.printf("%s upload skipped: no %s file\n", label, path);
        return true;
    }
    File file = LittleFS.open(path, FILE_READ);
    if (!file) {
        Serial.printf("%s upload failed: could not open %s\n", label, path);
        return false;
    }

    const bool asJson = settings.gpsApiFormat == "json";
    String batch;
    batch.reserve(kUploadBatchBytes + 512);
    size_t batchRecords = 0;
    size_t sentRecords = 0;
    size_t skippedLines = 0;
    bool ok = true;
    while (ok) {
        const bool more = file.available();
        if (more) {
            String line = file.readStringUntil('\n');
            line.trim();
            if (line.length() > 0) {
                // A line cut short by power loss would make the server reject
                // the whole batch on every retry, so drop it here instead.
                JsonDocument check;
                if (deserializeJson(check, line) || !check.is<JsonObject>()) {
                    ++skippedLines;
                } else {
                    batch += line;
                    batch += asJson ? ',' : '\n';
                    ++batchRecords;
                }
            }
        }
        if (batchRecords > 0 &&
            (!more || batchRecords >= kUploadBatchRecords ||
             batch.length() >= kUploadBatchBytes)) {
            if (asJson) batch = "[" + batch.substring(0, batch.length() - 1) + "]";
            ok = postRecords(batch, asJson, label, batchRecords);
            if (ok) sentRecords += batchRecords;
            batch = "";
            batchRecords = 0;
        }
        if (!more) break;
    }
    file.close();
    if (skippedLines > 0)
        Serial.printf("%s upload: skipped %u unreadable lines in %s\n", label,
                      (unsigned)skippedLines, path);
    if (!ok) {
        Serial.printf("%s upload incomplete after %u records; %s kept for retry\n",
                      label, (unsigned)sentRecords, path);
        return false;
    }
    if (!LittleFS.remove(path)) {
        Serial.printf("%s upload succeeded but %s could not be removed\n", label, path);
        return false;
    }
    Serial.printf("%s upload succeeded: %u records; %s removed\n", label,
                  (unsigned)sentRecords, path);
    return true;
}

void uploadPending() {
    if (lastUploadAttempt != 0 &&
        millis() - lastUploadAttempt < settings.uploadRetrySeconds * 1000UL) return;
    lastUploadAttempt = millis();
    const bool wigleOk = uploadWigle();
    const bool gpsOk = uploadJsonlFile(kGpsPath, "GPS");
    const bool wifiOk = uploadJsonlFile(kServerWifiPath, "AP");
    if (wifiOk) serverBssids.clear();
    lastStatus = wigleOk && gpsOk && wifiOk ? "Uploads complete" : "Upload retry pending";
    mqttPublishStats();
}

// ---------- Web dashboard (home network only) ----------
void handleAccessPoints() {
    JsonDocument doc;
    doc["gps_fix"] = lastAccessPointScanHadFix;
    JsonArray accessPoints = doc["access_points"].to<JsonArray>();
    for (uint16_t i = 0; i < lastAccessPointCount; ++i) {
        const WifiApSnapshot &ap = lastAccessPoints[i];
        JsonObject entry = accessPoints.add<JsonObject>();
        entry["ssid"] = ap.ssid;
        entry["excluded"] = isExcludedSsid(ap.ssid);
        entry["has_location"] = ap.hasCoordinates;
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
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "application/json", payload);
}

void handleStats() {
    JsonDocument doc;
    doc["gps_fix"] = hasValidFix();
    doc["satellites"] = gps.satellites.isValid() ? gps.satellites.value() : 0;
    if (hasValidFix()) {
        doc["latitude"] = gps.location.lat();
        doc["longitude"] = gps.location.lng();
    }
    doc["wifi_records"] = wifiRecords;
    doc["wifi6_records"] = wifi6Records;
    doc["gps_records"] = gpsRecords;
    doc["last_ap"] = lastAp;
    doc["status"] = lastStatus;
    doc["last_scan_aps"] = lastScanTotal;
    doc["last_scan_wifi6"] = lastScanWifi6;
    doc["free_bytes"] = storageMounted
        ? LittleFS.totalBytes() - LittleFS.usedBytes() : 0;
    doc["ip"] = WiFi.localIP().toString();
    doc["uptime_s"] = millis() / 1000;
    JsonArray accessPoints = doc["access_points"].to<JsonArray>();
    for (uint16_t i = 0; i < lastAccessPointCount; ++i) {
        const WifiApSnapshot &ap = lastAccessPoints[i];
        JsonObject entry = accessPoints.add<JsonObject>();
        entry["ssid"] = ap.ssid;
        entry["excluded"] = isExcludedSsid(ap.ssid);
        entry["has_location"] = ap.hasCoordinates;
        if (ap.hasCoordinates) {
            entry["latitude"] = ap.latitude;
            entry["longitude"] = ap.longitude;
        }
    }
    String payload;
    serializeJson(doc, payload);
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "application/json; charset=utf-8", payload);
}

void sendDashboard() {
    String page = FPSTR(kWebPage);
    page.replace("{{CSRF}}", htmlEscape(webCsrfToken));
    page.replace("{{HOME_SSID}}", htmlEscape(settings.homeSsid));
    page.replace("{{HOME_BSSID}}", htmlEscape(settings.homeBssid));
    page.replace("{{GPS_URL}}", htmlEscape(settings.gpsApiUrl));
    page.replace("{{FMT_OWNTRACKS}}",
                 settings.gpsApiFormat == "owntracks" ? "selected" : "");
    page.replace("{{FMT_JSON}}",
                 settings.gpsApiFormat == "json" ? "selected" : "");
    page.replace("{{MQTT_SERVER}}", htmlEscape(settings.mqttServer));
    page.replace("{{MQTT_PORT}}", String(settings.mqttPort));
    page.replace("{{MQTT_DEVICE}}", htmlEscape(settings.mqttDeviceName));
    page.replace("{{MQTT_USER}}", htmlEscape(settings.mqttUsername));
    page.replace("{{GPS_INTERVAL}}", String(settings.gpsLogIntervalSeconds));
    page.replace("{{WIFI_INTERVAL}}", String(settings.wifiScanIntervalSeconds));
    page.replace("{{UPLOAD_RETRY}}", String(settings.uploadRetrySeconds));
    page.replace("{{HOME_TIMEOUT}}", String(settings.homeConnectTimeoutSeconds));
    page.replace("{{EXCLUDED_SSIDS}}", [&]() {
        String list;
        for (const String &ssid : settings.excludedSsids) {
            if (list.length() > 0) list += '\n';
            list += htmlEscape(ssid);
        }
        return list;
    }());
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "text/html; charset=utf-8", page);
}

void sendFile(const char *path) {
    if (!LittleFS.exists(path)) {
        webServer.send(404, "text/plain; charset=utf-8", "No data");
        return;
    }
    File file = LittleFS.open(path, FILE_READ);
    webServer.streamFile(file, "text/csv");
    file.close();
}

bool readSecondsArgument(const char *name, uint32_t &value) {
    if (!webServer.hasArg(name)) return false;
    const String text = webServer.arg(name);
    if (text.length() == 0) return false;
    for (size_t i = 0; i < text.length(); ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    const long parsed = text.toInt();
    if (parsed < 1 || parsed > kMaxSettingSeconds) return false;
    value = static_cast<uint32_t>(parsed);
    return true;
}

void sendSettingsError(const String &message) {
    webServer.send(400, "text/plain; charset=utf-8", message);
}

void handleSaveSettings() {
    if (!webServer.hasArg("csrf") || webServer.arg("csrf") != webCsrfToken) {
        webServer.send(403, "text/plain; charset=utf-8", "Invalid form token.");
        return;
    }
    if (!webServer.hasArg("home_ssid") || !webServer.hasArg("home_bssid") ||
        !webServer.hasArg("gps_url") || !webServer.hasArg("gps_format") ||
        !webServer.hasArg("exclude_ssids")) {
        sendSettingsError("Missing one or more settings.");
        return;
    }

    RuntimeSettings candidate = settings;
    candidate.homeSsid = webServer.arg("home_ssid");
    candidate.homeBssid = webServer.arg("home_bssid");
    candidate.gpsApiUrl = webServer.arg("gps_url");
    candidate.gpsApiFormat = webServer.arg("gps_format");
    if (candidate.homeSsid.length() == 0 || candidate.homeSsid.length() > 32 ||
        candidate.homeBssid.length() > 17 || candidate.gpsApiUrl.length() > 512 ||
        (candidate.gpsApiFormat != "owntracks" &&
         candidate.gpsApiFormat != "json")) {
        sendSettingsError("Invalid network or GPS endpoint setting.");
        return;
    }

    const String homePassword = webServer.arg("home_pass");
    const String wigleToken = webServer.arg("wigle_token");
    if (homePassword.length() > 63 || wigleToken.length() > 512) {
        sendSettingsError("A password or token exceeds its allowed length.");
        return;
    }
    if (webServer.hasArg("clear_home_pass")) candidate.homePassword = "";
    else if (homePassword.length() > 0) candidate.homePassword = homePassword;
    if (webServer.hasArg("clear_wigle_token")) candidate.wigleToken = "";
    else if (wigleToken.length() > 0) candidate.wigleToken = wigleToken;

    const String mqttServer = webServer.arg("mqtt_server");
    const String mqttDevice = webServer.arg("mqtt_device");
    const String mqttUser = webServer.arg("mqtt_user");
    const String mqttPass = webServer.arg("mqtt_pass");
    if (mqttServer.length() > 128 || mqttDevice.length() > 128 ||
        mqttUser.length() > 128 || mqttPass.length() > 128) {
        sendSettingsError("An MQTT setting exceeds its allowed length.");
        return;
    }
    candidate.mqttServer = mqttServer;
    candidate.mqttDeviceName = mqttDevice;
    candidate.mqttUsername = mqttUser;
    const String mqttPortText = webServer.arg("mqtt_port");
    if (mqttPortText.length() == 0) {
        sendSettingsError("MQTT port is required.");
        return;
    }
    for (size_t i = 0; i < mqttPortText.length(); ++i) {
        if (mqttPortText[i] < '0' || mqttPortText[i] > '9') {
            sendSettingsError("MQTT port must be between 1 and 65535.");
            return;
        }
    }
    const long mqttPort = mqttPortText.toInt();
    if (mqttPort < 1 || mqttPort > 65535) {
        sendSettingsError("MQTT port must be between 1 and 65535.");
        return;
    }
    candidate.mqttPort = static_cast<uint16_t>(mqttPort);
    if (webServer.hasArg("clear_mqtt_pass")) candidate.mqttPassword = "";
    else if (mqttPass.length() > 0) candidate.mqttPassword = mqttPass;

    String error;
    if (!parseExcludedSsids(webServer.arg("exclude_ssids"),
                            candidate.excludedSsids, error)) {
        sendSettingsError(error);
        return;
    }
    if (!readSecondsArgument("gps_interval", candidate.gpsLogIntervalSeconds) ||
        !readSecondsArgument("wifi_interval", candidate.wifiScanIntervalSeconds) ||
        !readSecondsArgument("upload_retry", candidate.uploadRetrySeconds) ||
        !readSecondsArgument("home_timeout", candidate.homeConnectTimeoutSeconds)) {
        sendSettingsError("Intervals must be between 1 and 3600 seconds.");
        return;
    }
    if (!saveRuntimeSettings(candidate)) {
        lastStatus = "Preferences save failed";
        webServer.send(500, "text/plain; charset=utf-8",
                       "Could not save settings to device storage.");
        return;
    }
    settings = candidate;
    webServer.send(200, "text/html; charset=utf-8",
        "<!doctype html><meta name=\"viewport\" content=\"width=device-width\">"
        "<title>Settings saved</title><body style=\"background:#090e18;color:#eaf2ff;"
        "font:16px system-ui;padding:3rem\"><h1>Settings saved</h1>"
        "<p>The device is restarting and will reconnect using the saved settings.</p></body>");
    delay(700);
    ESP.restart();
}

void handleWhitelist() {
    if (!webServer.hasArg("csrf") || webServer.arg("csrf") != webCsrfToken) {
        webServer.send(403, "text/plain; charset=utf-8", "Invalid form token.");
        return;
    }
    if (!webServer.hasArg("ssid")) {
        sendSettingsError("Missing AP name.");
        return;
    }
    const String ssid = webServer.arg("ssid");
    if (ssid.length() == 0 || ssid.length() > 32 ||
        ssid.indexOf('\n') >= 0 || ssid.indexOf('\r') >= 0) {
        sendSettingsError("AP names must be 1 to 32 characters without line breaks.");
        return;
    }
    if (isExcludedSsid(ssid)) {
        webServer.send(200, "text/plain; charset=utf-8",
                       "Already on the never-log list.");
        return;
    }
    if (settings.excludedSsids.size() >= kMaxExcludedSsids) {
        webServer.send(409, "text/plain; charset=utf-8",
                       "The AP never-log list is limited to 32 names.");
        return;
    }
    if (!addToNeverLog(ssid)) {
        lastStatus = "Preferences save failed";
        webServer.send(500, "text/plain; charset=utf-8",
                       "Could not save the AP never-log list.");
        return;
    }
    webServer.send(200, "text/plain; charset=utf-8",
                   "Added to the never-log list.");
}

void startWebServer() {
    if (webRunning) return;
    webCsrfToken = String(static_cast<unsigned long>(esp_random()), HEX) +
                   String(static_cast<unsigned long>(esp_random()), HEX);
    webServer.on("/", HTTP_GET, sendDashboard);
    webServer.on("/save", HTTP_POST, handleSaveSettings);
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
    const size_t passwordLength = strlen(OTA_PASSWORD);
    if (passwordLength > 0 && passwordLength < 8) {
        if (!otaPasswordWarningShown) {
            Serial.println("OTA disabled: use a blank OTA_PASSWORD or configure at least 8 characters");
            otaPasswordWarningShown = true;
        }
        return;
    }

    ArduinoOTA.setHostname(OTA_HOSTNAME);
    if (passwordLength > 0) {
        ArduinoOTA.setPassword(OTA_PASSWORD);
    } else {
        Serial.println("OTA enabled without password protection");
    }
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
    beginGpsAtBaud(GPS_BAUD);
    storageMounted = LittleFS.begin(true);
    storageOk = storageMounted;
    if (storageMounted) {
        loadLoggedBssids(kWiglePath, "", wigleBssids);
        loadLoggedBssids(kServerWifiPath, "\"bssid\":\"", serverBssids);
    }
    loadRuntimeSettings();
    Serial.printf("Home Wi-Fi SSID configured: %s\n",
                  settings.homeSsid.length() > 0 ? "yes" : "no");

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
    findMyBeaconBegin();
}

void loop() {
    static bool wasConnected = false;
    processGpsInput();
    syncClockFromGps();
    mqttUpdate();
    findMyBeaconLoop();

    const uint32_t now = millis();
    storageOk = storageMounted && storageHasRoom();
    const bool fix = hasValidFix();

    if (fix && (lastGpsLogCheck == 0 ||
                now - lastGpsLogCheck >= settings.gpsLogIntervalSeconds * 1000UL)) {
        lastGpsLogCheck = now;
        if (shouldLogGpsRecord()) appendGpsRecord();
    }
    if (lastWifiScan == 0 ||
        now - lastWifiScan >= settings.wifiScanIntervalSeconds * 1000UL) {
        scanNetworks();
        lastWifiScan = millis();
    }

    if (homeAvailable && WiFi.status() != WL_CONNECTED &&
        settings.homeSsid.length() > 0) {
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
