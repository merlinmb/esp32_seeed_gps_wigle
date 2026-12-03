# XIAO ESP32-C6 GPS/Wigle logger (headless, Wi-Fi 6 aware)

A PlatformIO port of the M5StickC Plus2 GPS/Wigle logger for the **Seeed Studio XIAO ESP32-C6** and the **M5Stack GPS unit**. There is no display and no buttons: power it up and it logs.

- GPS-assisted Wi-Fi scanning, written as a Wigle CSV (`/wardrive.csv`).
- Wi-Fi 6 (802.11ax) detection, with a sidecar log (`/wifi6.csv`).
- Periodic GPS position logging (OwnTracks JSON Lines or JSON array).
- Automatic upload to Wigle and your GPS endpoint when the home AP is in range.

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
- Power the board from USB-C or a 5 V source on the `5V` pin. The GPS draws power from the same 5 V rail.
- Place the GPS antenna with a clear view of the sky; a first fix can take several minutes.
- To use other pins, change `GPS_RX_PIN` / `GPS_TX_PIN` in `include/config.h`.

## Setup

1. Copy `include/config.h.example` to `include/config.h`.
2. Set the home Wi-Fi credentials, Wigle basic token (Base64 of `apiName:apiToken`), GPS API URL and `EXCLUDED_SSIDS`.
3. Open this folder in VS Code with PlatformIO and build/upload `seeed_xiao_esp32c6` over USB-C.
4. Open the serial monitor at 115200 baud for debug output (optional).

The project uses the community [pioarduino](https://github.com/pioarduino/platform-espressif32) platform because the official `espressif32` platform does not provide an Arduino core with ESP32-C6 support. The flash layout has one 2 MiB app slot and a ~1.8 MiB LittleFS partition; firmware updates go over USB.

> Note: this port was written without access to a build environment, so it has not been compiled or run on hardware. Please build it and report any issues.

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
- The home AP and `EXCLUDED_SSIDS` are never logged.
- Timestamps use GPS UTC, then NTP (after the first home connection), then uptime. There is no RTC.
- Logging stops if free storage drops below `MIN_FREE_STORAGE_BYTES`.
- When the home AP is seen, the device connects, serves read-only stats and uploads files, then keeps retrying every `UPLOAD_RETRY_SECONDS`.
- The home-network web server (unencrypted, no login) provides `http://<device-ip>/api/stats`, `/wardrive.csv` and `/wifi6.csv`. Keep it on a trusted network.
- Settings are compile-time only in `config.h`; there is no runtime dashboard.
- Optional MQTT publishes an init message and stats while on the home network.
