# XIAO ESP32-C6 GPS/Wigle logger (headless, Wi-Fi 6 aware)

A PlatformIO port of the M5StickC Plus2 GPS/Wigle logger for the **Seeed Studio XIAO ESP32-C6** and the **M5Stack GPS unit**. There is no display and no buttons: power it up and it logs.

- GPS-assisted Wi-Fi scanning, written as a Wigle CSV (`/wardrive.csv`).
- Wi-Fi 6 (802.11ax) detection, with a sidecar log (`/wifi6.csv`).
- Periodic GPS position logging (OwnTracks JSON Lines or JSON array).
- Automatic upload to Wigle and your GPS endpoint when the home AP is in range.
- The GPS export schema and self-hosted InfluxDB/OpenFreeMap receiver guidance are in [serverPlan/instructions.md](serverPlan/instructions.md).

## Wiring

The M5Stack GPS unit has a 4-pin Grove (HY2.0-4P) cable. Cut or use a Grove-to-Dupont breakout.

| GPS unit (Grove wire) | XIAO ESP32-C6 pin | Notes |
|-----------------------|-------------------|-------|
| Red (VCC, 5 V)        | `5V`              | Powers the GPS from USB/5 V |
| Black (GND)           | `GND`             | |
| White (GPS **TX**)    | `D7` (GPIO17, RX) | GPS data into the board |
| Yellow (GPS **RX**)   | `D6` (GPIO16, TX) | Optional; board to GPS |

```
GPS unit            XIAO ESP32-C6
Red    ───────────  5V
Black  ───────────  GND
White  (GPS TX) ──  D7 / GPIO17 (RX)
Yellow (GPS RX) ──  D6 / GPIO16 (TX)
```

Notes:

- Wire colours match the original project's Grove mapping (white = GPIO33 RX, yellow = GPIO32 TX on the StickC). If your unit differs, confirm with the label on the unit and swap the two data wires if you get no NMEA data.
- The GPS module's TX is 3.3 V logic, which is safe for the ESP32-C6. Never feed 5 V into a GPIO.
- The M5Stack Unit GPS (AT6558) normally uses **9600 bps**, though some v1.1 units may use **115200 bps**. The firmware tries 115200 and 9600 in turn until it receives a valid NMEA sentence.
- The module's flashing fix LED indicates receiver status; it is independent of the UART baud rate.
- Power the board from USB-C or a 5 V source on the `5V` pin. The GPS draws power from the same 5 V rail.
- Place the GPS antenna with a clear view of the sky; a first fix can take several minutes.
- To use other pins, change `GPS_RX_PIN` / `GPS_TX_PIN` in `include/config.h`.

## Setup

1. Copy `include/config.h.example` to `include/config.h`.
2. Set the home Wi-Fi credentials, Wigle basic token (Base64 of `apiName:apiToken`), `GPS_INGEST_TOKEN` (the `GPS_INGEST_TOKEN` value from `gps_logger`'s `.env`; the M5StickC uses its own token), and `EXCLUDED_SSIDS`. The GPS API URL defaults to `https://gps.mgbeets.com/ingest/gps`; the firmware migrates the previous bare-host URL in saved settings.
3. Open this folder in VS Code with PlatformIO and build/upload `seeed_xiao_esp32c6` over USB-C.
4. OTA is available while connected to the configured home AP. Set `OTA_PASSWORD` to at least 8 characters in `include/config.h` to require authentication, or leave it blank for unauthenticated OTA. For authenticated uploads, set the same value in the `OTA_PASSWORD` environment variable when running the upload command. Only use blank-password OTA on a trusted network.
5. Open the USB serial monitor at 115200 baud for debug output (optional). The GPS UART baud is detected by trying 115200 and 9600.

Serial diagnostics report whether the configured home AP appears in scans, Wi-Fi connection status, assigned IP/gateway, and web/OTA service startup. Password values are never printed; an explicit warning is logged when OTA is enabled without password protection.

The project uses the community [pioarduino](https://github.com/pioarduino/platform-espressif32) platform because the official `espressif32` platform does not provide an Arduino core with ESP32-C6 support. The OTA-capable flash layout has two 1.56 MiB app slots and a 768 KiB LittleFS partition. Install the new partition layout once over USB; this repartitions flash and may erase existing LittleFS logs, so back them up first. Subsequent network uploads use `pio run -e seeed_xiao_esp32c6_ota -t upload` (in PowerShell, first set `$env:OTA_PASSWORD` to the same configured password).

> The firmware builds with `pio run`; operation of the dashboard and device has not been verified on physical hardware.

## Status LED

The onboard user LED (GPIO15, active low) is the only feedback:

| LED | Meaning |
|-----|---------|
| Slow blink (1 Hz) | No GPS fix; nothing is logged |
| Off with a short flash after each scan | GPS fix, logging |
| Solid on | Connected to home Wi-Fi (uploading / web stats) |
| Rapid blink | Storage failure or full; logging stopped |

## Wi-Fi 6 scanning

The ESP32-C6 supports 802.11ax on **2.4 GHz only** (no 5 GHz or 6 GHz), so Wi-Fi 6 APs are only seen on channels 1-13. This firmware:

- Enables the `b/g/n/ax` protocols on the station interface.
- Scans with the ESP-IDF API (`esp_wifi_scan_start` / `esp_wifi_scan_get_ap_records`) instead of the Arduino wrapper, because only the raw records expose the `phy_11ax` flag and the HE BSS colour.
- Records WPA3-SAE, OWE and WPA3 enterprise auth modes properly.
- Writes every AP to the normal Wigle CSV, which is unchanged because the Wigle format has no PHY field.
- Writes APs that advertise 802.11ax to `/wifi6.csv` with extra `BssColor`, `BssColorDisabled` and `Phy` columns (`WIFI6_LOG_ENABLED` in `config.h`).
- Reports per-scan and total Wi-Fi 6 counts in the stats and over MQTT.

## Behaviour

- Scans every `WIFI_SCAN_INTERVAL_SECONDS`; APs are only logged with a current GPS fix.
- GPS records are checked at the configured log interval and, after the first fix, written only when the position has moved more than 15 m or fresh GPS speed exceeds 5 km/h. This avoids repeated stationary coordinates.
- The home AP and `EXCLUDED_SSIDS` are never logged.
- Timestamps use GPS UTC, then NTP (after the first home connection), then uptime. There is no RTC.
- Logging stops if free storage drops below `MIN_FREE_STORAGE_BYTES`.
- When the home AP is seen, the device connects, serves the live dashboard and uploads files, then keeps retrying at the configured interval.
- The home-network dashboard at `http://<device-ip>/` shows live GPS, logging, storage, and scan status; unique AP names and scan coordinates; and links to the WiGLE and Wi-Fi 6 CSV files.
- The dashboard lets you add AP names to the never-log list and edit home Wi-Fi, upload, MQTT, and scan/log interval settings. Changes are persisted in device Preferences and take effect after restart. Values in `config.h` are used as first-boot defaults.
- `/api/access-points` and `/api/stats` provide JSON data. The server is unauthenticated and unencrypted; anyone on the home LAN can change settings, so keep it on a trusted network.
- Optional MQTT publishes an init message and stats while on the home network.

## Server uploads

Each Wi-Fi access point seen with a GPS fix is written once per pending file (deduplicated by BSSID, so many APs sharing one SSID and hidden networks are all kept) to the WiGLE CSV and to `/wifi.jsonl` as a `{"_type":"wifi",...}` record with BSSID, SSID, RSSI, channel, authentication, Wi-Fi 6 flag and position. `/gps.jsonl` and `/wifi.jsonl` are sent to the GPS endpoint with the same token and format; the server shows the access points as a map layer. Uploads are sent in batches of up to 100 records; a file is removed only after every batch succeeds, and the server ignores batches it has already stored. Lines that are not valid JSON (for example after a power loss mid-write) are skipped and reported on the serial console. `/wifi.jsonl` stops growing at 192 KiB until it uploads. APs uploaded to WiGLE stay remembered until the device reboots, or until an upload with more than 4000 remembered, so a parked device does not resend its neighbours. WiGLE uploads are sent at most once an hour, separately from the GPS server uploads.
