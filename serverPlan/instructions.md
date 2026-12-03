# GPS Log Export and Self-Hosted Map Receiver

This document describes the GPS data exported by the XIAO ESP32-C6 logger and a
receiver architecture for accepting it, storing it in InfluxDB, and displaying
the track on an OpenFreeMap dark basemap.

## 1. Device configuration

The default GPS endpoint is `https://gps.mgbeets.com/ingest/gps`. The bare
host URL does not accept ingestion requests. The device sends the
upload as an HTTP `POST` to the exact URL configured in its dashboard (or
`GPS_API_URL` in `include/config.h` for the first-boot default). The URL must be
reachable from the ESP32 while it is connected to its configured home Wi-Fi.

Recommended settings:

- **GPS endpoint URL:** `https://gps.mgbeets.com/ingest/gps`
- **GPS payload format:** `owntracks`
- **GPS bearer token:** set `GPS_INGEST_TOKEN` in `include/config.h`; when
  non-empty, the firmware attaches it to every GPS upload

An empty endpoint URL disables GPS uploads; pending records remain on the
device until an endpoint is configured.

Use the receiver's HTTPS URL if TLS is configured. The device currently uses
`WiFiClientSecure::setInsecure()` for HTTPS, so it encrypts the connection but
does not validate the server certificate. Keep the receiver on a trusted LAN
unless certificate validation is added to the firmware.

## 2. GPS record schema

The device writes one compact JSON object per line to LittleFS as
`/gps.jsonl`. The file is a JSON Lines (NDJSON) stream, not a single JSON
document.

Example record:

```json
{"_type":"location","tid":"C6","tst":1764777600,"lat":47.6205,"lon":-122.3493,"alt":18.2,"acc":0.9,"vac":32.4,"sat":8,"ts":"2025-12-03T00:00:00Z"}
```

| Key | JSON type | Meaning |
|---|---|---|
| `_type` | string | Always `"location"`. |
| `tid` | string | Tracker identifier; currently always `"C6"`. It is not unique across devices. |
| `tst` | number | Unix time in seconds when the clock is valid; otherwise uptime in seconds. |
| `lat` | number | Latitude in decimal degrees (WGS 84). |
| `lon` | number | Longitude in decimal degrees (WGS 84). |
| `alt` | number | Altitude in meters; `0` if altitude is invalid. |
| `acc` | number | GPS HDOP value (dimensionless, **not** accuracy in meters); `0` if HDOP is invalid. |
| `vac` | number | GPS speed in kilometers per hour; `0` if speed is invalid. |
| `sat` | number | Satellite count; `0` if unavailable. |
| `ts` | string | UTC ISO-8601 timestamp when the system clock is valid; otherwise an uptime-in-milliseconds string. |

Coordinates are only recorded while the GPS location fix is valid. The first
valid fix is recorded; later records are considered at the configured GPS log
interval and are written only when the coordinates differ and either the
distance from the last recorded point is **greater than 15 m** or GPS speed is
**greater than 5 km/h**. Exact repeated latitude/longitude pairs are skipped.

### Timestamp handling

The system clock is set from valid GPS date/time and can later synchronize with
NTP after the device connects to its home network. When `tst` is at least
`1577836800` (2020-01-01 UTC), it can be treated as Unix seconds and used as the
event timestamp in InfluxDB. Smaller values are uptime, not Unix time. For
uptime records, use the receiver's ingestion time as the InfluxDB point time
and optionally retain the device uptime in a separate field. Do not parse the
fallback `ts` string as a wall-clock timestamp.

## 3. HTTP upload contract

The device uploads the complete pending GPS log file in one HTTP `POST`:

### `owntracks` format (recommended)

- `Content-Type: application/jsonl`
- Body: newline-separated JSON records, each terminated by a newline

```text
{"_type":"location","tid":"C6","tst":1764777600,"lat":47.6205,"lon":-122.3493,"alt":18.2,"acc":0.9,"vac":32.4,"sat":8,"ts":"2025-12-03T00:00:00Z"}
{"_type":"location","tid":"C6","tst":1764777610,"lat":47.6208,"lon":-122.3490,"alt":18.5,"acc":0.8,"vac":21.0,"sat":9,"ts":"2025-12-03T00:00:10Z"}
```

### `json` format

- `Content-Type: application/json`
- Body: a JSON array containing all pending records

```json
[
  {"_type":"location","tid":"C6","tst":1764777600,"lat":47.6205,"lon":-122.3493,"alt":18.2,"acc":0.9,"vac":32.4,"sat":8,"ts":"2025-12-03T00:00:00Z"},
  {"_type":"location","tid":"C6","tst":1764777610,"lat":47.6208,"lon":-122.3490,"alt":18.5,"acc":0.8,"vac":21.0,"sat":9,"ts":"2025-12-03T00:00:10Z"}
]
```

When `GPS_INGEST_TOKEN` is non-empty, every upload also contains:

```http
Authorization: Bearer <GPS_INGEST_TOKEN value>
```

The device treats any `2xx` response as successful and then deletes
`/gps.jsonl`. For a non-`2xx` response it retains the file and retries later,
including any records appended since the previous attempt. Therefore, the
receiver must validate and durably accept the entire request before returning
`2xx`; return an error status if any record was not accepted.

Uploads are **at least once**: the server may receive the same records again if
the device does not receive the successful response. Make ingestion
idempotent. A practical approach is to hash a normalized record together with
a server-assigned device identity and keep that ID in a durable deduplication
store. The payload's `tid` is always `"C6"` and must not be used as the sole
identity if multiple devices will upload.

## 4. Suggested Docker services

Use a Docker Compose project with these services:

1. **GPS API** — accepts the POST contract above, validates records, performs
   idempotency checks, and writes points to InfluxDB.
2. **InfluxDB 2.x** — stores GPS measurements in a persistent volume. Keep its
   admin/write token in Docker secrets or environment configuration, not in
   frontend JavaScript.
3. **Web app** — serves the map and requests track data from the GPS API.
4. **Optional reverse proxy** — provides HTTPS and routes `/ingest/gps` to the
   API and browser API paths to the same backend.

Keep InfluxDB on the internal Compose network; expose only the API and web app
to the LAN. Use persistent volumes for both InfluxDB and any deduplication
database. Do not expose write credentials or connect the browser directly to
InfluxDB.

## 5. Receiver validation and InfluxDB mapping

The ingestion API should:

- Accept `application/jsonl` as newline-delimited objects and
  `application/json` as an array.
- Enforce a request-size and record-count limit appropriate for the device's
  pending batch.
- Validate `_type == "location"`, `tid`, numeric fields, and latitude/longitude
  ranges (`-90..90` and `-180..180`).
- Treat `acc` as HDOP and `vac` as km/h; do not relabel either as meters or
  meters/second.
- Authenticate the `GPS_INGEST_TOKEN` bearer value using a constant-time
  comparison.
- Write the full valid batch to InfluxDB and only then return `2xx`.

Suggested InfluxDB measurement:

- **Measurement:** `gps`
- **Tags:** `device` (assigned by the server, e.g. `xiao-c6-01`) and optionally
  `tid`
- **Fields:** `lat`, `lon`, `alt_m`, `hdop`, `speed_kmh`, `satellites`,
  `device_tst_s`, and optionally `device_ts`
- **Point timestamp:** `tst` converted from Unix seconds to nanoseconds when
  valid; otherwise use server ingestion time and retain uptime separately

Do not use changing coordinates as tags; that causes high series cardinality.
InfluxDB point identity is measurement + tag set + timestamp, so account for
records with the same second-resolution `tst` when generating point timestamps.
Use a stable deduplication key for retries, while preserving distinct fixes that
happen to share the same timestamp.

## 6. Map API and OpenFreeMap display

Keep database queries behind the API. Provide read-only browser endpoints such
as:

- `GET /api/track?device=xiao-c6-01&from=<ISO-time>&to=<ISO-time>` — returns a
  GeoJSON `FeatureCollection` of ordered GPS points, or a `LineString` plus
  point features.
- `GET /api/latest?device=xiao-c6-01` — returns the most recent fix and its
  timestamp.

InfluxDB stores each field separately, so the query should pivot/group records
by their point timestamp before constructing GeoJSON. GeoJSON coordinate order
is **longitude, latitude** (the reverse of the GPS JSON field order).

Use MapLibre GL JS in the web app and set the map style URL to:

```text
https://tiles.openfreemap.org/styles/dark
```

Add the API's GeoJSON as a MapLibre source, render the route as a line and
locations as points, and update the latest point without exposing InfluxDB
credentials. Keep map attribution visible and follow OpenFreeMap's current
usage guidance.

## 7. End-to-end setup checklist

1. Start InfluxDB and create an organization, bucket, and write token.
2. Start the API and web app with the database credentials supplied through
   Compose secrets or environment variables.
3. Confirm the API can write a sample record to InfluxDB and return track
   GeoJSON in chronological order.
4. Make the API reachable from the ESP32 on the home network.
5. Set `GPS_INGEST_TOKEN` in `include/config.h` and keep the receiver's expected
   token in Docker secrets or environment configuration. The URL defaults to
   `https://gps.mgbeets.com/ingest/gps`; save other dashboard settings and allow
   the device to restart.
6. Confirm the receiver accepts both one-record and multi-record batches.
7. Verify a successful response only follows a complete durable write, and
   test that retrying an identical request does not create duplicates.
8. Open the map and verify points and route use `[lon, lat]` coordinates on the
   OpenFreeMap dark style.
