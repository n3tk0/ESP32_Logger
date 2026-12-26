# ESP32 Environmental Sensing Platform — Architecture v5.0

> Evolution of Water Logger v4.2.0 → Multi-Sensor Environmental Platform
> Target: XIAO ESP32-C3 (single-core RISC-V, primary) + ESP32 dual-core (optional)

---

## 1. System Architecture Diagram

```
┌─────────────────────────────────────────────────────────────────────────┐
│                        HARDWARE LAYER                                   │
│  SDS011  PMS5003  BME280  ENS160  YF-S201  Rain  Wind  DS1302  SD/FS   │
└────────────┬──────────────────────────────────────────────┬────────────┘
             │ UART/I2C/SPI/Pulse/Analog                    │ SPI/I2C
             ▼                                              ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                       SENSOR PLUGIN LAYER                               │
│  ┌──────────┐ ┌──────────┐ ┌──────────┐ ┌──────────┐ ┌──────────┐    │
│  │SDS011    │ │BME280    │ │PMS5003   │ │YF-S201   │ │ENS160    │    │
│  │Sensor    │ │Sensor    │ │Sensor    │ │Sensor    │ │Sensor    │    │
│  └──────────┘ └──────────┘ └──────────┘ └──────────┘ └──────────┘    │
│  ┌──────────┐ ┌──────────┐                                             │
│  │Rain      │ │Wind      │   All implement ISensor interface           │
│  │Sensor    │ │Sensor    │                                             │
│  └──────────┘ └──────────┘                                             │
└─────────────────────┬───────────────────────────────────────────────────┘
                      │ SensorReading structs
                      ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                    FREERTOS TASK PIPELINE                               │
│                                                                         │
│  ┌───────────────┐    sensorQ     ┌───────────────────┐                │
│  │  SensorTask   │───────────────►│  ProcessingTask   │                │
│  │  (prio 3)     │                │  (prio 2)         │                │
│  │               │                │  normalize        │                │
│  │  - tick all   │                │  validate         │                │
│  │    sensors    │                │  aggregate        │                │
│  │  - ISR pulses │                │  (LTTB/AVG/       │                │
│  │  - UART read  │                │   MIN/MAX/RAW)    │                │
│  └───────────────┘                └────────┬──────────┘                │
│                                            │                           │
│                              ┌─────────────┼──────────────┐            │
│                              │             │              │            │
│                              ▼             ▼              ▼            │
│                    ┌──────────────┐ ┌──────────────┐ ┌──────────────┐ │
│                    │ StorageTask  │ │  ExportTask  │ │   WebTask    │ │
│                    │ (prio 1)     │ │  (prio 1)    │ │ (AsyncWS)   │ │
│                    │             │ │              │ │              │ │
│                    │ JSON lines  │ │ MQTT         │ │ /api/data    │ │
│                    │ SD+LittleFS │ │ HTTP POST    │ │ Chart.js     │ │
│                    │ rotation    │ │ Sensor.Comm  │ │ SPA          │ │
│                    └──────────────┘ │ openSenseMap │ └──────────────┘ │
│                                     └──────────────┘                  │
└─────────────────────────────────────────────────────────────────────────┘
                                            │
                                            ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                      STORAGE LAYER                                      │
│                                                                         │
│  SD Card present?                                                       │
│  ├── YES: /logs/YYYY-MM-DD.jsonl  (full history on SD)                 │
│  │        LittleFS used as cache / fast-read layer                     │
│  └── NO:  /logs/YYYY-MM-DD.jsonl  (LittleFS, auto-rotating)           │
│                                                                         │
│  Always:                                                                │
│  /config.bin              — binary device config (v12, unchanged)      │
│  /platform_config.json    — NEW: sensor + export + aggregation config  │
│  /logs/YYYY-MM-DD.jsonl   — JSON lines sensor data (raw, immutable)    │
└─────────────────────────────────────────────────────────────────────────┘
```

---

## 2. Folder / File Structure

```
Water_logger/
├── Logger.ino                          ← entry point (keep, minimal changes)
├── platformio.ini                      ← NEW: PlatformIO build config
├── ARCHITECTURE.md                     ← this file
├── docs/
│   ├── MIGRATION_PLAN.md
│   └── API_REFERENCE.md
│
├── www/                                ← existing SPA (extend only)
│   ├── index.html                      ← add "Core Logic" + "Datalog" pages
│   ├── web.js                          ← extend with new API calls
│   ├── style.css
│   └── chart.min.js
│
└── src/
    ├── core/
    │   ├── Config.h                    ← existing (UNCHANGED)
    │   ├── Globals.h/.cpp              ← existing (extend minimally)
    │   └── SensorTypes.h              ← NEW: SensorReading, enums, units
    │
    ├── managers/                       ← ALL existing (UNCHANGED)
    │   ├── ConfigManager.h/.cpp
    │   ├── HardwareManager.h/.cpp
    │   ├── StorageManager.h/.cpp
    │   ├── DataLogger.h/.cpp
    │   ├── WiFiManager.h/.cpp
    │   └── RtcManager.h/.cpp
    │
    ├── sensors/
    │   ├── ISensor.h                  ← NEW: pure virtual interface
    │   ├── SensorManager.h/.cpp       ← NEW: plugin registry
    │   ├── SensorConfig.h             ← NEW: per-sensor JSON config
    │   └── plugins/
    │       ├── BME280Sensor.h/.cpp    ← NEW: temp/humidity/pressure (I2C)
    │       ├── SDS011Sensor.h/.cpp    ← NEW: PM2.5/PM10 (UART)
    │       ├── PMS5003Sensor.h/.cpp   ← NEW: PM2.5/PM10 (UART)
    │       ├── YFS201Sensor.h/.cpp    ← NEW: water flow (pulse)
    │       ├── ENS160Sensor.h/.cpp    ← NEW: TVOC/eCO2 (I2C)
    │       ├── SGP30Sensor.h/.cpp     ← NEW: TVOC/eCO2 (I2C)
    │       ├── RainSensor.h/.cpp      ← NEW: rain gauge (pulse+time)
    │       └── WindSensor.h/.cpp      ← NEW: anemometer (pulse freq)
    │
    ├── pipeline/
    │   ├── DataPipeline.h/.cpp        ← NEW: queue init, routing
    │   ├── AggregationEngine.h/.cpp   ← NEW: LTTB + time buckets
    │   └── Normalizer.h/.cpp          ← NEW: unit conversion, spike filter
    │
    ├── storage/
    │   ├── JsonLogger.h/.cpp          ← NEW: JSON lines writer
    │   └── HybridStorage.h/.cpp       ← NEW: SD+LittleFS routing
    │
    ├── export/
    │   ├── IExporter.h                ← NEW: exporter interface
    │   ├── ExportManager.h/.cpp       ← NEW: registry + scheduling
    │   ├── MqttExporter.h/.cpp        ← NEW: MQTT (PubSubClient)
    │   ├── HttpExporter.h/.cpp        ← NEW: generic HTTP POST
    │   ├── SensorCommunityExporter.h/.cpp
    │   └── OpenSenseMapExporter.h/.cpp
    │
    ├── tasks/
    │   ├── TaskManager.h/.cpp         ← NEW: xTaskCreate + queue handles
    │   ├── SensorTask.h/.cpp          ← NEW: sensor tick loop
    │   ├── ProcessingTask.h/.cpp      ← NEW: normalize + aggregate
    │   ├── StorageTask.h/.cpp         ← NEW: write JSON lines
    │   └── ExportTask.h/.cpp          ← NEW: dispatch to exporters
    │
    └── web/
        ├── WebServer.h/.cpp           ← existing (add new routes only)
        └── ApiHandlers.h/.cpp         ← NEW: /api/data + /api/sensors
```

---

## 3. Class Design

### 3.1 Core Types (`src/core/SensorTypes.h`)

```cpp
enum SensorQuality : uint8_t {
    QUALITY_UNKNOWN   = 0,
    QUALITY_GOOD      = 1,
    QUALITY_ESTIMATED = 2,
    QUALITY_ERROR     = 3,
};

struct SensorReading {
    uint32_t timestamp;      // Unix epoch seconds
    char     sensorId[17];   // unique sensor instance id, e.g. "env_indoor"
    char     sensorType[12]; // plugin type: "bme280", "sds011", "yfs201"
    char     metric[16];     // "temperature", "pm25", "flow_rate", etc.
    float    value;
    char     unit[12];       // "C", "ug/m3", "L/min", "hPa", "%", etc.
    SensorQuality quality;
};

// JSON lines representation:
// {"ts":1710000000,"id":"env_indoor","sensor":"bme280",
//  "metric":"temperature","value":21.4,"unit":"C","q":1}
```

**These arrays are hard limits, and overrunning one is silent.**
`SensorReading::make()` copies with `strncpy(dst, src, sizeof(dst) - 1)`, so a
metric name of 16 characters is stored as 15 with no error at compile time or
run time — and every later `strcmp()` against the full name then misses, which
makes the metric look present (the plugin advertises it, MQTT discovery
publishes it) while nothing ever reads it. `humidity_ambient` was exactly that
and never worked. Budget **15 characters for `metric`**, 11 for `unit` and
`sensorType`, 16 for `sensorId`; `tools/check_metric_names.py` (run in the
`api-docs` CI job) fails the build on a literal that would truncate.

### 3.2 Sensor Interface (`src/sensors/ISensor.h`)

```cpp
class ISensor {
public:
    virtual ~ISensor() = default;

    // Called once; config is the sensor's JSON object from platform_config.json
    virtual bool        init(JsonObjectConst config)    = 0;

    // Fill `out` and return true on valid reading
    virtual bool        read(SensorReading& out)        = 0;

    // For multi-metric sensors: fill array, return count
    virtual int         readAll(SensorReading* out, int maxOut) {
        if (read(out[0])) return 1;
        return 0;
    }

    virtual const char* getType()            const = 0;
    virtual const char* getName()            const = 0;
    virtual uint32_t    getReadIntervalMs()  const { return 5000; }
    virtual bool        isEnabled()          const { return _enabled; }

protected:
    bool     _enabled = false;
    char     _id[17]  = {};
};

using SensorFactory = ISensor* (*)();
```

### 3.3 SensorManager (`src/sensors/SensorManager.h`)

```cpp
class SensorManager {
public:
    // Register plugin factory at compile time
    void registerPlugin(const char* type, SensorFactory factory);

    // Load platform_config.json, instantiate & init enabled sensors
    bool loadAndInit(fs::FS& fs, const char* path = "/platform_config.json");

    // Called from SensorTask every iteration
    // Returns number of readings pushed to queue
    int tick(QueueHandle_t sensorQueue, uint32_t now);

    int     count()          const;
    ISensor* get(int index);
    ISensor* getById(const char* id);

private:
    static constexpr int MAX_SENSORS = 16;
    ISensor*     _sensors[MAX_SENSORS] = {};
    int          _count = 0;

    struct PluginEntry {
        char           type[16];
        SensorFactory  factory;
    };
    static constexpr int MAX_PLUGINS = 16;
    PluginEntry    _plugins[MAX_PLUGINS];
    int            _pluginCount = 0;

    uint32_t       _lastRead[MAX_SENSORS] = {};
};
```

### 3.4 Aggregation Engine (`src/pipeline/AggregationEngine.h`)

```cpp
enum AggMode : uint8_t {
    AGG_RAW  = 0,
    AGG_AVG  = 1,
    AGG_MIN  = 2,
    AGG_MAX  = 3,
    AGG_LTTB = 4,  // DEFAULT
    AGG_SUM  = 5,
};

enum TimeBucket : uint16_t {
    BUCKET_RAW   = 0,
    BUCKET_1MIN  = 1,
    BUCKET_5MIN  = 5,
    BUCKET_1HOUR = 60,
    BUCKET_1DAY  = 1440,
};

class AggregationEngine {
public:
    // LTTB: reduce inLen points to maxPoints preserving visual shape
    // Returns actual output count
    static size_t lttb(const SensorReading* in, size_t inLen,
                       SensorReading* out, size_t maxPoints);

    // Bucket readings into time windows, apply aggMode per bucket
    static size_t bucket(const SensorReading* in, size_t inLen,
                         SensorReading* out, size_t outMaxLen,
                         TimeBucket bucketMins, AggMode mode);

    // Combined pipeline: bucket → LTTB if still over maxPoints
    static size_t aggregate(const SensorReading* in, size_t inLen,
                            SensorReading* out, size_t outMaxLen,
                            TimeBucket bucketMins, AggMode mode,
                            size_t maxPoints = 500);
};
```

### 3.5 Exporter Interface (`src/export/IExporter.h`)

```cpp
class IExporter {
public:
    virtual ~IExporter() = default;

    virtual bool        init(JsonObjectConst config)                      = 0;
    virtual bool        send(const SensorReading* readings, size_t count) = 0;
    virtual const char* getName()     const = 0;
    virtual bool        isEnabled()   const = 0;
    virtual uint8_t     maxRetries()  const { return 3; }
    virtual uint32_t    retryDelayMs()const { return 5000; }
};

using ExporterFactory = IExporter* (*)();
```

### 3.6 FreeRTOS Task Architecture

```cpp
// src/tasks/TaskManager.h — queue handles (extern, shared across tasks)
extern QueueHandle_t sensorQueue;    // SensorReading, depth 20
extern QueueHandle_t storageQueue;   // SensorReading, depth 32
extern QueueHandle_t exportQueue;    // SensorReading, depth 32
extern SemaphoreHandle_t webDataMutex;   // guards ring buffer
extern SemaphoreHandle_t configMutex;    // guards config reload

// Task priorities
#define TASK_PRIO_SENSOR   3
#define TASK_PRIO_PROCESS  2
#define TASK_PRIO_STORAGE  1
#define TASK_PRIO_EXPORT   1

// Stack sizes (bytes) — tuned for ESP32-C3 (38KB DRAM)
#define STACK_SENSOR    4096
#define STACK_PROCESS   6144   // LTTB needs local buffer
#define STACK_STORAGE   4096
#define STACK_EXPORT    8192   // WiFi + TLS overhead
```

---

## 4. Data Pipeline Detail

```
ISensor::readAll()
    │
    │  SensorReading[] (raw)
    ▼
sensorQueue
    │
    ▼
ProcessingTask
    ├── Normalizer (unit conversion, range check, 3σ spike filter)
    ├── HeaterModule::tick()  (MODULE_HEATER_ENABLED, 1 Hz)
    │     Runs BEFORE the queue receive so it also fires on the 100 ms
    │     timeout path — the stale-probe fail-safe has to keep working
    │     precisely when no readings are arriving. Reads its control
    │     inputs from ReadingCache, not from the queue.
    ├── In-memory ring buffer (lock-free SPSC, runtime capacity:
    │     16 KB internal SRAM, or up to 4 MB in PSRAM when present —
    │     see webRingBufInit(). Currently the only store of recent
    │     readings, since the FS query path is not wired up yet.
    │     /api/latest and sparklines read its newest end directly;
    │     /api/data still caps a request at 300 raw readings.
    │     Backward scans are bounded by RING_SCAN_LIMIT_* so a metric
    │     missing from a large ring cannot stall webDataMutex.)
    │                   │
    │              webDataMutex  ←── WebTask reads for /api/data
    │
    ├──► storageQueue ──► StorageTask ──► JsonLogger
    │                                      ├── SD:  /logs/YYYY-MM-DD.jsonl
    │                                      └── LFS: /logs/YYYY-MM-DD.jsonl
    │
    └──► exportQueue  ──► ExportTask  ──► ExportManager
                                            ├── MqttExporter
                                            ├── HttpExporter
                                            ├── SensorCommunityExporter
                                            └── OpenSenseMapExporter

INVARIANT: Raw data written to JsonLogger is NEVER modified.
           Aggregation is read-time only (API + visualization).
```

---

## 5. Config System Extension

Backward-compatible strategy: keep `/config.bin` at v12 **unchanged**.
New functionality configured via `/platform_config.json` (JSON, human-editable).

### `/platform_config.json` Schema

```json
{
  "version": 1,
  "sensors": [
    {
      "id": "flow_main",
      "type": "yfs201",
      "enabled": true,
      "interface": "pulse",
      "pin": 21,
      "pulses_per_liter": 450.0,
      "calibration": 1.0,
      "read_interval_ms": 1000
    },
    {
      "id": "env_indoor",
      "type": "bme280",
      "enabled": true,
      "interface": "i2c",
      "sda": 6,
      "scl": 7,
      "address": 118,
      "read_interval_ms": 10000
    },
    {
      "id": "dust_outdoor",
      "type": "sds011",
      "enabled": false,
      "interface": "uart",
      "uart_rx": 20,
      "uart_tx": -1,
      "baud": 9600,
      "work_period_min": 1
    },
    {
      "id": "rain_gauge",
      "type": "rain",
      "enabled": false,
      "interface": "pulse",
      "pin": 9,
      "mm_per_pulse": 0.2794
    },
    {
      "id": "wind_speed",
      "type": "wind",
      "enabled": false,
      "interface": "pulse",
      "pin": 8,
      "sample_window_ms": 3000
    }
  ],
  "aggregation": {
    "default_mode": "lttb",
    "default_bucket_min": 5,
    "max_points": 500,
    "raw_retention_days": 7,
    "ring_buffer_size": 1000
  },
  "export": {
    "mqtt": {
      "enabled": false,
      "broker": "192.168.1.100",
      "port": 1883,
      "topic_prefix": "waterlogger",
      "client_id": "",
      "username": "",
      "password": "",
      "qos": 0,
      "retain": false,
      "interval_ms": 60000
    },
    "http": {
      "enabled": false,
      "url": "http://192.168.1.100:8086/api/v2/write",
      "method": "POST",
      "headers": {},
      "interval_ms": 60000
    },
    "sensor_community": {
      "enabled": false,
      "interval_ms": 145000
    },
    "opensensemap": {
      "enabled": false,
      "box_id": "",
      "access_token": "",
      "sensor_ids": {}
    }
  },
  "storage": {
    "mode": "primary"
  }
}
```

---

## 6. Local API Reference

> **This section is verified in CI.** `tools/check_api_docs.py` extracts every
> route registered in `src/web/` and fails the build if any is missing from the
> endpoint index below. When you add a `server.on(...)` route, add a row here
> (or allow-list it in the script if it is a captive-portal/SPA route).

### 6.1 Authentication & CSRF

Read-only (`GET`) endpoints are open on the local network. **Mutating routes go
through `requireMutatingAuth()` = rate-limit + CSRF.** The CSRF token is a
per-boot 128-bit value from `GET /api/csrf-token`, supplied as a **`?csrf=`
query parameter** (`CsrfToken::require()` reads the token from a form field *or*
the query string, so JSON-body routes are covered too). The SPA's
`postWithCsrf()` / `settingsSave()` helpers attach it automatically; the PROGMEM
failsafe page fetches it before each mutating call.

`WEB_BASIC_AUTH_ENABLED` (compile-time) is an **orthogonal** layer — HTTP Basic
Auth enforced by a handler gate registered first — and applies whether or not it
is compiled in; the CSRF/rate-limit layer above is always present.

The **Auth** column in the index uses:

| Tag | Meaning |
|---|---|
| `read` | Read-only; no CSRF (a few side-effecting GETs are marked `CSRF`) |
| `CSRF` | `requireMutatingAuth` — rate-limit **and** a valid `?csrf=` token |
| `first-run` | Allowed only while `g_setupRequired` (provisioning); 403 afterwards |

### 6.2 Endpoint index

**System & status**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/status` | read | Full snapshot (identity + runtime + theme) |
| GET | `/api/identity` | read | Device id / name / board / firmware |
| GET | `/api/runtime` | read | Heap, uptime, boot count, FS usage |
| GET | `/api/live` | read | Live legacy water-cycle snapshot (polled) |
| GET | `/api/diag` | read | Diagnostics / observability blob (R19) |
| GET | `/api/log` | read | Serial log from the RTC ring: previous boot's tail (with the panic report after a PANIC), then this boot (text/plain) |
| GET | `/api/recent_logs` | read | Tail of the in-RAM log ring |
| GET | `/api/changelog` | read | Bundled `changelog.txt` |
| GET | `/api/csrf-token` | read | Issues the per-boot CSRF token |
| GET | `/api/theme` | read | Current theme tokens |

**Sensors & data**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/sensors` | read | Registered sensors + status |
| GET | `/api/sensors/read_now` | read | Force a synchronous read of all sensors |
| GET | `/api/latest` | read | Latest value per sensor/metric; 503 + `Retry-After: 1` when the reply finds no heap |
| GET | `/api/sparks` | read | Overview sparklines in one request: `s=<sensor>:<metric>,...` (up to 12), `from`, `to`, `limit` (40); each series as `/api/data?agg=raw&mode=lttb` gives it, values only. 503 + `Retry-After` when the heap budget has no unit |
| GET | `/api/data` | read | Aggregated time-series (params in §6.3) |
| GET | `/api/backup` | read | Download a full config/data backup |
| POST | `/api/ingest` | token | Accept readings pushed by a remote node (`FEATURE_REMOTE_NODES`) |
| GET | `/kindle` | read | Server-rendered e-ink dashboard (`FEATURE_KINDLE_DASHBOARD`) |
| GET | `/kindle/probe` | read | Reports the reader's viewport, DPR and user agent, to pick `KINDLE_PAGE_W` |
| GET | `/kindle/clear` | read | Full-screen black/white frames to clear e-ink ghosting, then back to `/kindle` |
| GET | `/kindle/pkg.tar` | open | The Kindle dashboard package on offer, for a reader updating itself, with `x-MD5` (`docs/KINDLE_UPDATE.md` §3) |
| GET | `/kindle/forecast` | read | Queue a forecast fetch now (one a minute at most), then back to `/kindle`; `?t=1` answers `ok`, `wait <s>`, `off` or `offline` (no station link, nothing queued); `?t=1&w=1` only polls, `pending` or `done` (`MODULE_FORECAST_ENABLED`) |

`/api/ingest` is the one mutating route that does **not** go through
`requireMutatingAuth()`. That chain checks a CSRF token, which exists to stop a
browser being made to issue a state-changing request on the strength of
credentials it carries automatically. A sensor node has no cookie jar, no
session and no origin, so there is nothing for CSRF to protect and no way for
the node to obtain a token. It is gated by the shared `INGEST_TOKEN` (header
`X-Ingest-Token` or `?token=`), the same rate limiter as every other mutating
route, and whatever Basic Auth is compiled in globally.

Its optional `ts` became authoritative when remote readings were allowed to
keep the time they were measured, so it is now checked rather than believed.
The batch's `ts` describes readings sampled **now**, so a stamp more than 120 s
from the collector's clock in either direction is a stamp that is wrong: it is
dropped and the reading is dated on arrival instead. That is the same 120 s the
pipeline uses to tell live readings from backfill, so a live `/api/ingest`
reading cannot be one its own pipeline then hides from the dashboard and from
alerts. The reading itself is never dropped for this.

The body is accumulated across TCP segments, like `/api/firstrun` and
`/api/kindle/slots`. It has to be: the cap is 6 KB (a 4 KB buffered batch plus
the node's config, `docs/NODE_CONFIG.md` §3) and the ESP32's MSS is about 1460
bytes, so a batch large enough to need the cap always arrives split.
`tools/check_body_handlers.py` holds every body handler in `src/web` to that.
The accumulator (`accumulateBody()` in `IngestHandler.cpp`) is shared with the
`/api/nodes/*` POSTs below.

Since `docs/NODE_CONFIG.md` §3 the body may also carry `cfg_rev`, `cfg` and
`cfg_error`, and the reply then gains `cfg` when the node is behind its
desired config (the whole document, or `{"rev":N}` alone to confirm a local
edit). An empty `readings` array is accepted and marks the node alive.

**A reading may carry `dt_s`: how many seconds before the batch it was taken.**
That is how a node hands over what it buffered through an outage, and it is the
same field meaning the same thing as `EnvSample::dt_s` in the ESP-NOW protocol
— a node with no clock cannot send an absolute time, but it can always say how
long ago. Ages are clamped to 24 h, and are ignored entirely when the
collector's own clock is unset: anchoring an age to a clock that is not set
produces a 1970 date, and a gap beats a wrong one.

A batch is sent **oldest first**, and the endpoint splits it the same way the
ESP-NOW path does. The newest reading of each metric goes to
`RemoteIngest::put()` — the mailbox slot the dashboard, `/api/nodes` and "last
seen" read. Everything older goes to `putHistorical()`, which queues each one
as a distinct measurement. Both halves matter: a whole backlog sent to the
mailbox is overwritten to its last sample microseconds after arriving, and a
newest reading sent to the queue leaves a node that is posting perfectly
reading as offline on every screen.

```json
{"ok":true,"accepted":31,"stored":3,"queued":28,"rejected":0,
 "held":true,"no_clock":false,"room":0,"clock_rejected":false}
```

`accepted` is **the length of the prefix of the batch the collector consumed** —
stored, queued, or judged unusable — and it is the only number a node needs:
**it drops exactly that many from the front of its own buffer and keeps the
rest, in order, to offer again.** `held` says the batch stopped early.

The **current value of each metric is written before that prefix is walked**,
and outside the rule entirely. The history queue is one queue for every node,
drained by each node's own sensor plugin — so a node that posts with a valid
token but has no `remote` sensor configured fills it with entries nothing will
ever drain, and `room` is then zero for everybody. A batch is oldest-first, so
its first reading is backfill and the prefix would stop on it, leaving the
current readings at the end unreached and every other node reading as offline
while posting perfectly. The mailbox needs no room — one slot per (node,
metric), already allocated — so it is filled first. A live reading the prefix
does not reach is simply offered again next cycle; `put()` is a mailbox, and
writing it twice is writing it once.

"Current" means **newest of its metric in the batch _and_ no older than 120 s**,
the same window `readingIsBackfilled()` uses. Both halves are load-bearing: a
node handing over an hour-long outage sends it as four batches, and "newest in
this batch" is true of one reading per metric in *every* one of them — without
the age test, batch 1's newest went to the mailbox, batch 2's overwrote it, and
nine of sixty-four buffered samples were deleted on arrival by the rule that
exists to stop the mailbox eating a backlog.

`stored` and `queued` do **not** have to sum to `accepted`. The mailbox pass
runs over the whole batch, so a current reading past the point the prefix
stopped is counted in `stored` while the node still holds it — and offers it
again, which is harmless because a mailbox written twice is a mailbox written
once. `accepted` is the only number the node acts on.

There are **two** reasons a batch stops early, and `no_clock` says which. The
first is backpressure. The history queue holds
`REMOTE_HISTORY_SLOTS` (64) readings and drains a handful per sensor tick,
while the reference node offers up to 192 from an hour-long outage.
`putHistorical()` never refuses for want of room — it sheds its oldest entry,
the only thing it can do for ESP-NOW, where the node is asleep by the time the
frame is parsed — so letting it run would shred two thirds of that outage
inside the collector seconds after the node went to the trouble of keeping it.
An HTTP node is still on the line and has the larger buffer, so it is told to
wait instead: the loop stops at the first backfill reading there is no room
for, and `room` says how much space is left. A reading the collector *cannot*
use is consumed rather than left to block the queue behind it, because sending
it again would fail the same way for ever.

The second is that the collector's own clock is not set yet. `dt_s` is an age,
and an age needs something to be subtracted from; until NTP lands there is
nothing, so `isBackfill()` answers false for everything. Those readings used to
fall through to the mailbox and the batch came back fully accepted — a node
handing over an hour-long outage to a collector that had **just rebooted** was
told to drop all forty-eight after forty-seven had overwritten each other,
which is precisely the window the node's ring exists for. They are held now
(`held: true, no_clock: true`), and the mailbox pass keeps the dashboard
current throughout: only the history waits.

A collector that predates `accepted` answers without it; a node reads its
absence as "the whole batch", which is what an older collector did with it.
`clock_rejected` is how a node with a drifting clock finds out it has one. A
collector with no clock of its own cannot judge and takes `ts` as sent.

**Alerts**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/alerts` | read | Alert rules + engine state |
| GET | `/api/alerts/toasts` | read | Pending alert toasts |
| POST | `/api/alerts` | CSRF | Replace the whole alert-rule document |
| POST | `/api/alerts/snooze` | CSRF | Snooze a firing alert |

A rule holds one to three conditions, and fires when all of them have held for
`expr.duration_s`:

```json
{"id": "storm", "name": "Storm coming", "enabled": true, "actions": ["toast"],
 "expr": {"sensor": "outside", "metric": "pressure", "op": "drop",
          "value": 3.6, "window_s": 10800, "duration_s": 0},
 "and": [{"sensor": "outside", "metric": "humidity", "op": ">", "value": 70}]}
```

`>`, `>=`, `<`, `<=` and `==` compare the reading. `drop` and `rise` compare how
far it now is below the highest, or above the lowest, value of the last
`window_s` seconds (300 to 10800). They work on five-minute means kept in RAM
(`src/alerts/AlertCond.h`), so after a restart a change is counted only from the
restart. A condition whose sensor has been quiet for 90 minutes, or for two of
its own intervals when that is longer, does not hold.
`quiet` is the opposite: it holds once `sensor` has given no reading at all for
`value` minutes (`metric` is empty). `AlertEngine::tick()` counts the silence from
ProcessingTask's loop, so it needs no reading to fire; the count starts at zero
after a restart and when the rule is changed. The last value of a node is repeated
as live for up to two minutes, and the alert comes that much later.
A toast or history entry has the first condition's reading in `value` and, when
there are several, all of them in `values`; for a change that is its size. A POST
with one bad rule (no `id`, an unknown `op`, a change of 0 or less, too many
conditions) is refused whole, and so is one that cannot be saved.

`actions` are `toast` (a notice in the browser), `mqtt`, and `kindle` (the rule's
name across the top of the e-ink page while it is firing).

**Modules**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/modules` | read | Module index (status chips) |
| GET | `/api/modules/:id` | read | Module detail + config |
| GET | `/api/modules/:id/schema` | read | The module's form schema, gzipped (404 without a form) |
| POST | `/api/modules/:id` | CSRF | Save `{enabled, config}` |
| POST | `/api/modules/:id/enable` | CSRF | Fast enable/disable (`?on=1`) |
| POST | `/api/modules/:id/restart` | CSRF | `stop()` + `start()` without changing enable |
| GET | `/api/modules/wifi/scan` | read | Cached Wi-Fi scan results |
| GET | `/api/modules/wifi/test` | read | Poll a Wi-Fi credential-test result (rate-limited) |
| POST | `/api/modules/wifi/test` | CSRF | Start a Wi-Fi credential test |
| GET | `/wifi_scan_start` | CSRF | Kick off an async Wi-Fi scan (side-effecting GET) |
| GET | `/wifi_scan_result` | read | Poll async Wi-Fi scan results |

**ESP-NOW battery nodes** (`FEATURE_ESPNOW_INGEST`)

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/espnow/status` | read | Nodes, battery, last seen, and the drop counters |
| POST | `/api/espnow/pair` | CSRF | Open a pairing window (`seconds`, 30–600) |
| POST | `/api/espnow/node` | CSRF | Rename a node (`label`) or change its `interval` |
| POST | `/api/espnow/add` | CSRF | Provision a node by `mac` + `node_id`, bypassing pairing |
| POST | `/api/espnow/config` | CSRF | Radio-wide settings — currently `offline_intervals` |
| POST | `/api/espnow/forget` | CSRF | Drop a node's radio peer and its slot |

**Remote WiFi Nodes** (`FEATURE_REMOTE_NODES`)

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/remote/status` | read | List HTTP WiFi nodes, metrics, age, and online status |
| GET | `/api/nodes/config` | read | One node's desired/reported config, status and caps (`?key=w:<name>` or `e:<id>`) |
| POST | `/api/nodes/config` | CSRF | Edit a node's config (JSON `{"key","config"}`); validated, then a new rev |
| GET | `/api/nodes/handover` | read | Network handover progress: ready / pending / offline nodes |
| POST | `/api/nodes/handover` | CSRF | `start` (hand every node the next network), `switch`, `cancel` (JSON body) |
| GET | `/api/nodes/fw` | read | Node firmware images on the SD card and every target's update status (`docs/NODE_OTA.md` §2.3) |
| POST | `/api/nodes/fw` | CSRF | `start` / `cancel` a rollout (`keys` or `"all"`), `delete` an image, `min_mv` (JSON body) |
| POST | `/api/nodes/fw/upload` | CSRF | Upload a node image (multipart, field `fw`); checked, then offered to the chosen nodes |
| GET | `/api/nodes/fw/bin` | ingest token | The image for a WiFi node (`?kind=esp8266`, `X-Ingest-Token`), with `x-MD5` |

The node configuration routes are `docs/NODE_CONFIG.md` §7, built with
`FEATURE_REMOTE_NODES` (both kinds of node). Each node's config lives in
`/nodes/w_<name>.json` or `/nodes/e_<id>.json` (`src/nodes/NodeCfgStore`),
and `/api/espnow/status` and `/api/remote/status` carry a per-node `cfg`
summary so the lists need no request per row. A key with no file behind it —
a node that has not reported its settings yet — is answered with nulls, not a
404. Secrets are never returned: each comes back as `""` with a `*_set` flag.
The handover `switch` saves the network settings exactly as `/save_network`
does (it shares `applyNetworkForm()`) and restarts.

`/api/espnow/add` exists because pairing needs the node awake, in range and
holding the right key at the moment somebody clicks a button — fine on a bench,
awkward for a node already sealed in a box on a roof, whose MAC is printed on
the module. It adds a slot and a radio peer, not trust: the node still has to
hold the shared key for anything it sends to decrypt, so a mistyped MAC
produces a node that never reports rather than one that reports a stranger's
readings. A MAC already registered under a different id is refused (409) rather
than accepted, because `add()` keys on `node_id` and would otherwise give one
radio two slots, one of which could never be anything but offline.

`offline_intervals` is stored in NVS rather than in `config.bin`. It is a
diagnostic threshold, not part of the device's identity, and putting one byte in
the config struct would have cost a migration on every deployed device. 0 means
"use the built-in `ESPNOW_OFFLINE_INTERVALS`", and the endpoint answers with the
*effective* value so the form shows what the device will actually use. The same
figure drives both the summary count and the per-node badges — they are computed
from one read, because computing them from two is how the badge came to say
"offline" beside a count that said none were.

The counters in `/api/espnow/status` are not decoration. "No readings are
arriving" has several very different causes — a mismatched key, a moved
channel, an unprovisioned node, frames arriving faster than the tick drains
them — and from the outside they look identical. `malformed`,
`unknown_node`, `replayed`, `ring_full` and `discover_bad_sig` are what tell
them apart.

`history_collapsed` and `history_no_clock` are the same argument applied to
backfill, and they are two numbers rather than one because they ask for
opposite fixes: a backlog queue that keeps overflowing wants a bigger queue,
while a burst that arrives with no clock on either side wants NTP or an RTC,
and no amount of queue will help it. `history_refused` counts backfill the
mailbox could not take at all: a queued reading names its (node, metric) by
the pair's slot in the latest-value table, and a pair with no slot found the
table full of other metrics.

`skew_s` is how far a node's clock is from the collector's, in seconds,
positive when the node is behind. It is measured rather than reported: every
`DataMsg` already carries the node's own epoch, so the difference costs the
node no extra byte on the air, no extra wake, and no flash write on a device
that spends its life asleep. Crossing `ESPNOW_SKEW_WARN_S` also writes a line
to `/error_log.txt`, at most once an hour per node — see `docs/ESPNOW_NODE.md`.

The measurement lives in a runtime array beside the node table rather than in
`EspNowNode`, and deliberately so: the table is persisted as raw structs, so a
new field there changes `sizeof()`, makes `loadNodes()` discard the saved file,
and costs every deployed node a re-pair. A live figure retaken on the next
report is not worth that. It is therefore empty after a reboot until each node
next reports.

Three fields are deliberately `null` rather than zero. `rssi` is unavailable on
Arduino core 2.x (IDF 4.4 hands the receive callback no signal information),
`days` is null whenever `batteryDaysLeft()` refuses to answer — too little
history, or a slope inside the noise — and `skew_s` is null until the node has
reported with a clock set on both sides. A zero in any of them would read as a
measurement, and for `skew_s` a particularly convincing one: a perfectly
synchronised node.

**E-ink dashboard** (`FEATURE_KINDLE_DASHBOARD`)

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/kindle/config` | read | How `/kindle` is drawn, plus its build-time width |
| POST | `/api/kindle/config` | CSRF | Face, weight, clock style, formats, which blocks are drawn (the clock too), the page's shape, its rotation (the FBInk panel's and the browser page's apart), and how often the FBInk reader sets its clock |
| GET | `/api/kindle/slots` | read | What is in each of the eleven places, plus the layout's own vocabulary; 503 until they have been read |
| POST | `/api/kindle/slots` | CSRF | Replace the whole layout (JSON body); 503 until the stored one has been read |
| GET | `/api/kindle/pkg` | read | The Kindle dashboard package on the SD card, whether it is offered, and every reader seen with its version and update status (`docs/KINDLE_UPDATE.md` §2) |
| POST | `/api/kindle/pkg` | CSRF | `action=offer` / `stop` offering the package to the readers, or `delete` it (form) |
| POST | `/api/kindle/pkg/upload` | CSRF | Upload a Kindle dashboard package (multipart, field `pkg`: `esp32dash-kindle-<version>.tar`); checked, then stored unoffered |

**The layout is fixed; what goes in it is not.** The page used to be six
hardwired readings — the outdoor sensor's temperature, humidity and pressure and
the indoor sensor's temperature, humidity and AQI — which is a fine dashboard
for exactly one hardware configuration. Twenty sensor plugins between them
publish twenty-nine distinct metrics and the page could reach six; worse, it
insisted on the six, so a BMP280 outdoors rendered a dash where its humidity
would have been, forever, in a space nothing else could use.

A free list of readings that packed itself into rows replaced that, and went too
far: a page that can show anything has no shape, and it rearranged itself
whenever a sensor went quiet. What it is now is **eleven named places** — a
headline and the value beside it, a grid of up to three across and two deep, and
a row of up to three under the clock — each of which names a sensor, a metric, a
caption, its decimals, four switches and one of four grey levels. Adding PM2.5
from an SDS011 on the balcony is putting it in a place.

**An empty place is skipped and the ones after it close up**, which is the
BMP280 case and the reason any of this exists. Every row then divides its own
width by however many cells it ended up with, so two readings are two halves
rather than two of three thirds with the last one white, and four are two rows
of two rather than three and a lone cell. It is also how the indoor row becomes
two fields instead of three: leave the third unconfigured.

No place carries a size or a coordinate, and deliberately: the same page is
rendered at 600x800 by an FBInk shell script and at 1072x1448 by a CSS page, so
pixel positions chosen for one are wrong for the other, and the type scale was
measured on the panel rather than chosen by taste. The place decides how big its
number is; the reader decides which number it is. Both renderers are handed the
result of ONE `kdResolveZones()` call, so the visibility rule, the unit
conversion and the rounding cannot differ between screens.

The layout lives in `/config/kindle_slots.json`, not in `config.bin`, following
the split the rest of the firmware makes: scalars in the binary struct, lists of
configured things in JSON under `/config/`. It costs no migration, which
matters — every field added to `DeviceConfig` puts every deployed device through
`loadConfig()`'s migration path, and eleven places would have been another 600
bytes of it. An absent file means "never configured" and yields defaults that
reproduce the old page, built from whichever two sensors the device was already
pointed at.

`/kindle/data` emits the places as `Z_<PLACE>_*` keys alongside the older fixed
`OUT_*`/`IN_*` ones, so a Kindle running an earlier copy of `update_dash.sh`
keeps working from the keys it knows. It also sends the width of each value and
unit in thousandths of the type size, because FBInk draws one size per call and
will not report how wide it drew anything.


The page being configured has no settings of its own and never will: it is
served to a reader with no JavaScript and, on some firmware, a five-way pad
instead of a touch panel. So the browser configures it and the reader displays
it. A save takes effect on the panel's next repaint — nothing is pushed, and
nothing needs reloading, because the renderer reads `config.kindle` each time.

What is settable is argued in `src/web/KindleSkin.h`: the choices with no
single right answer (face, weight, clock, units) are, and the sizes and greys
that were measured in a browser are not. `page_w` is reported read-only for the
same reason — it is a build-time constant every size in the stylesheet is
derived from, and a reader on which the layout looks wrong needs to know where
the number came from rather than hunting for a control that does not exist.

**Platform & settings**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/platform_config` | read | Raw `platform_config.json` |
| POST | `/api/platform_reload` | CSRF | Trigger live reload + restart |
| POST | `/save_platform` | CSRF | Replace `platform_config.json` with a streamed JSON body, after checking that it arrived whole and is a configuration. Any refusal is a non-200 with `{"ok":false,"error":…}` and leaves the old file |
| POST | `/save_device` | CSRF | Device name / id / storage view |
| POST | `/save_hardware` | CSRF | Pin map / hardware config |
| POST | `/save_network` | CSRF | Wi-Fi / AP / hostname |
| POST | `/save_time` | CSRF | NTP / timezone / DST |
| POST | `/save_theme` | CSRF | Theme / accent / density / chart source |
| POST | `/save_datalog` | CSRF | Data log: file, rotation, retention, format, sensor rows and columns (each with how its interval is combined: `avg`/`min`/`max`/`last`/`sum`) |
| POST | `/api/next-id` | CSRF | Generate a device id from the MAC |
| POST | `/api/regen-id` | CSRF | Legacy alias of `/api/next-id` |
| GET | `/export_settings` | read | Download all settings as JSON |
| POST | `/import_settings` | CSRF | Restore settings from an uploaded JSON (413 above 8 KB) |
| POST | `/api/mqtt/ha_discovery` | CSRF | Ask ExportTask to publish Home Assistant MQTT discovery: 202 when queued, 409 with the MQTT export off |

**Time**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| POST | `/set_time` | CSRF | Set the RTC clock manually |
| POST | `/sync_time` | CSRF | Trigger an NTP sync |
| GET | `/api/time_sync_status` | read | Poll the NTP sync result |
| POST | `/rtc_protect` | CSRF | Toggle RTC write-protect |

**Data log & boot counter**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| POST | `/api/datalog/create` | CSRF | Create a new datalog file |
| POST | `/api/datalog/switch` | CSRF | Switch the active datalog file |
| POST | `/flush_logs` | CSRF | Flush the RAM log buffer to the FS |
| POST | `/backup_bootcount` | CSRF | Persist the boot counter to the FS |
| POST | `/restore_bootcount` | CSRF | Restore the boot counter from the FS |

**Files & storage**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/filelist` | read | List a directory (sanitized `dir` param) |
| GET | `/download` | read | Download a file |
| POST | `/delete` | CSRF | Delete a file |
| POST | `/mkdir` | CSRF | Create a directory |
| POST | `/move_file` | CSRF | Move / rename a file |
| POST | `/upload` | CSRF | Upload a file (multipart) |
| POST | `/api/format_filesystem` | CSRF | Format LittleFS (safe-mode recovery) |
| POST | `/factory_reset` | CSRF | Wipe config + reboot |

**OTA & firmware**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| GET | `/api/ota/status` | read | Running/previous partition + rollback state |
| POST | `/api/ota/confirm` | CSRF | Mark the current firmware stable |
| POST | `/api/ota/rollback` | CSRF | Revert to the previous partition + reboot |
| POST | `/do_update` | CSRF | Upload a firmware `.bin` |
| POST | `/restart` | CSRF | Reboot the device |

**Diagnostics & provisioning**

| Method | Route | Auth | Purpose |
|---|---|---|---|
| POST | `/api/i2c_scan` | CSRF | Scan an I2C bus (`?bus=N`, default 0; the bus must already be configured by a sensor) |
| GET | `/firstrun` | read | Serve the first-run wizard HTML |
| GET | `/api/board-profiles` | read | Available board profiles, the active one, and `suggested` (the board this build is for) |
| POST | `/api/firstrun` | first-run | Provision board / pins / mode (only while `g_setupRequired`) |

### 6.3 Selected payloads

**`GET /api/data`** — aggregated time-series query.

| Param  | Values                          | Default |
|--------|---------------------------------|---------|
| from   | Unix timestamp                  | now-24h |
| to     | Unix timestamp                  | now     |
| sensor | sensor id (e.g. `env_indoor`)   | all     |
| metric | metric name (e.g. `pm25`)       | all     |
| agg    | raw, 1m, 5m, 1h, 1d             | 5m      |
| mode   | raw, avg, min, max, lttb        | lttb    |
| limit  | 1–5000                          | 500     |

```json
{
  "from": 1710000000, "to": 1710086400, "agg": "5m", "mode": "lttb",
  "sensor": "env_indoor", "metric": "temperature", "count": 287,
  "data": [
    {"ts": 1710000000, "v": 20.1},
    {"ts": 1710000300, "v": 20.4}
  ]
}
```

**`GET /api/sensors`**

```json
{
  "sensors": [
    {
      "id": "env_indoor", "type": "bme280", "name": "BME280 Environmental",
      "enabled": true, "last_read_ts": 1710086380,
      "metrics": ["temperature","humidity","pressure","dew_point","humidity_amb"], "status": "ok"
    }
  ]
}
```

`metrics` is what the sensor actually emits with its current configuration, not
a fixed catalogue for the type: `humidity_amb` appears only when a self-heating
correction is configured (`ambient_temp_sensor`, or a temperature calibration
that moves the number). Without one it is dropped, because it would be a
bit-for-bit copy of `humidity` — see §BME280/BME688 self-heating.

Each sensor also carries `last_values`, one entry per metric:
`"temperature": {"v": 21.4, "u": "C", "ts": 1710086380, "q": 1}`. `q` is the
reading's quality; the pages take a remote metric for late by `q` = 3 and not
by its age, because a node sends each metric at its own interval.

**`GET /api/modules`** — schema-driven module manager. Each registered `IModule`
(`wifi`, `ota`, `theme`, `datalog`, `time`) is listed with a description, a live
status chip and an enable toggle.

```json
[
  {
    "id": "wifi", "name": "Wi-Fi", "enabled": true, "hasUI": true,
    "description": "Station/AP connection, credentials and static-IP settings.",
    "status": { "text": "MyNet · 192.168.1.20 · -58 dBm", "tone": "ok" }
  }
]
```

`description` and `status` are optional (a module omits `status` when it has no
live signal; a disabled module returns none). `tone` ∈ `ok | warn | err | dim`.
Both come from the `IModule` hooks `getDescription()` and `statusJson(JsonObject)`;
`statusJson()` must be cheap and non-blocking — it runs on the AsyncTCP worker,
once per module per request (no FS scans, no network round-trips).

**`GET /api/modules/:id`** adds the per-module `config` object:

```json
{
  "id": "time", "name": "Time", "enabled": true, "hasUI": true,
  "config": { "ntpServer": "pool.ntp.org", "timezone": 1, "dstRule": 0, "dstOffsetHours": 0 }
}
```

**`GET /api/modules/:id/schema`** is the form that `config` is edited in, for a
module with `hasUI`: `{"fields":[ … ]}`. It is stored in the firmware gzipped
and sent that way, with `Content-Encoding: gzip`, like the failsafe page — the
browser inflates it. The sources are `src/modules/schemas/<id>.json`;
`scripts/gen_module_schemas.py` validates them and generates
`src/modules/ModuleSchemas.h` (committed; a PlatformIO pre-script and CI's
`--check` keep the two in step). Firmware before this route sent the schema
inside the detail as a JSON string, and the settings page still reads that.

Schema field keys: `id`, `type` (`string`/`int`/`float`/`bool`/`enum`/`color`/
`password`/`ipv4`), `label`, `min`/`max`/`step`, `unit`, `group`, `help`,
`showIf` (`"otherField"` or `{"field":value}`), and `options` (required for
`enum` — `{"v":<value>,"l":"<label>"}` objects; `v` is stored, `l` is displayed).

---

## 7. Export Formats

### MQTT Topics

```
{prefix}/device/{deviceId}/sensor/{sensorId}/{metric}
  Payload: {"ts":1710000000,"value":21.4,"unit":"C","q":1}

{prefix}/device/{deviceId}/status
  Payload: {"uptime":3600,"heap":45000,"rssi":-67,"ts":1710086400}
```

### Sensor.Community

```
POST https://api.sensor.community/v1/push-sensor-data/
X-Pin: 1   (SDS011=1, BME280=11, SHT31=7)
X-Sensor: esp32-{deviceId}
Content-Type: application/json

{
  "software_version": "WaterLogger v5.0",
  "sensordatavalues": [
    {"value_type":"P1","value":"18.1"},
    {"value_type":"P2","value":"12.4"}
  ]
}
```

### openSenseMap

```
POST https://api.opensensemap.org/boxes/{boxId}/data
Authorization: Bearer {access_token}
Content-Type: application/json

[
  {"sensor":"SENSOR_ID_TEMP","value":"21.4"},
  {"sensor":"SENSOR_ID_HUM", "value":"58.2"}
]
```

---

## 8. Thread Safety

```
FreeRTOS queue (built-in thread safety):
  sensorQueue    SensorTask  → ProcessingTask
  storageQueue   ProcessingTask → StorageTask
  exportQueue    ProcessingTask → ExportTask

Mutexes:
  fsMutex        serializes ALL filesystem writes (see below) — the single
                 most safety-critical lock in the firmware
  webDataMutex   ProcessingTask (write) ↔ WebTask (read) ring buffer
  configMutex    config and sensor list: web saves ↔ SensorTask/SlowSensorTask
  wireMutex      ALL I2C buses (SensorManager reads ↔ /api/i2c_scan).
                 Deliberately one lock for both controllers rather than
                 one each: two buses really can run concurrently, but the
                 transfers are short and seconds apart, so the contention
                 is irrelevant and a single lock keeps the scan endpoint
                 and the sensor tasks trivially correct against each other.
  HeaterModule
  ::_hwMutex     LEDC attach/detach bookkeeping. tick() runs on
                 ProcessingTask while stop()/start() arrive on the AsyncTCP
                 worker via /api/modules/heater/{enable,restart}. Held only
                 around attach/detach — never around a blocking call. stop()
                 de-energises the gate BEFORE taking it, so the safety
                 guarantee never depends on acquiring a lock.

Spinlock (portMUX):
  ReadingCache   latest value per (sensorId, metric). Written from
                 SensorTask AND SlowSensorTask inside tickFiltered, read by
                 BME688Sensor (for its ambient-temperature reference) and
                 HeaterModule. Deliberately NOT a FreeRTOS mutex and
                 deliberately not configMutex: BME688Sensor reads the cache
                 from inside tickFiltered, which already holds configMutex,
                 so a second take of that non-recursive mutex would deadlock.

ISR shared state (existing pattern, unchanged):
  volatile pulseCount   — ISR writes, SensorTask reads
  volatile flowDetected — ISR sets, SensorTask clears
  Critical sections: noInterrupts() / interrupts()
```

### 8.1 `fsMutex` — filesystem write serialization

Every writer to LittleFS/SD takes `fsMutex` (via the RAII `MutexGuard`, or the
`atomicWrite(fs, path, …, fsMutex)` helper). This includes the data log
writer (`datalogAppend`, src/storage/Datalog.cpp), `ConfigManager` (`saveConfig`/crash-recovery), `AlertEngine`
(`_save()`), `DataLogger`, `TrendStore` (the 24-hour chart's snapshot),
`EspNowIngest` (the node table), the boot-counter backup, and the streamed
`/save_platform` upload. Concurrent unserialized writes can interleave a
`tmp` open + `rename` against a log append and corrupt the filesystem, so a new
FS writer **must** hold `fsMutex`.

**Lock-ordering rule (critical — violating it deadlocks the StorageTask):**

`fsMutex` is a **plain, non-recursive** FreeRTOS mutex (`xSemaphoreCreateMutex`).
A task that already holds it must **not** re-acquire it deeper in the call
stack — `xSemaphoreTake` on a non-recursive mutex you already own blocks until
the 2 s timeout and returns `pdFALSE`.

- `StorageTask` takes `fsMutex` once per batch of rows, then calls
  `datalogAppend()` **under that lock**; `DataLogger::flushLogBufferToFS` does
  the same for the legacy rows. `datalogAppend`'s own rotation (a rename) and
  retention trim (`atomicWrite(…, nullptr)`) therefore run with the lock
  already held and **must not** re-take it. (Two such self-deadlocks were
  fixed in the #151 audit — they had silently disabled CSV rotation and
  dropped every flow run.)
- A helper reachable **both** with and without the lock held (e.g.
  `RtcManager::backupBootCount`, called from web handlers *and* from
  `DataLogger::flushLogBufferToFS` which already holds `fsMutex`) keeps its own
  `atomicWrite(…, fsMutex)`; the holding caller releases its guard
  (`MutexGuard::release()`) before invoking it. Do not make the callee
  lock-agnostic — fix it at the one call site that double-locks.
- `AlertEngine::_save()` runs on the AsyncTCP web task; it passes `fsMutex` to
  `atomicWrite` (previously `nullptr`, which raced StorageTask writes).

**`tools/check_fs_mutex.py` holds every file that writes the filesystem to
this.** The rule has no compiler behind it: code that breaks it compiles,
links, and works on the bench, because the missing thing is a line that is not
there. Two files got it wrong months apart — the trend snapshot
(`TrendStore`) and the ESP-NOW node table (`EspNowIngest`), both writing from
`loop()` while `StorageTask` appended log rows. The check is deliberately
coarse: it asks whether a file that opens for writing, removes, renames or
makes a directory has *heard of* `fsMutex` at all, in code or in a comment. A
function whose writes run under its caller's lock — `datalogAppend` —
says so in a comment and passes, which is right, because it must not
re-acquire a non-recursive mutex it already holds.

---

## 9. Time Handling

```
Priority:
  1. DS1302 RTC (valid + set)  →  authoritative source for timestamps
  2. NTP synced                →  write epoch to RTC (UTC), use for timestamps
  3. Neither                   →  relative from millis(), quality=ESTIMATED

Storage:  everything is stored in UTC — log timestamps, RTC contents and the
          /api/data epochs. After an NTP sync the RTC is written from
          gmtime_r(), so it always holds UTC regardless of the configured zone.
Display:  all human-facing paths convert with localtime_r(). The zone is a POSIX
          TZ string built from timezone + dstRule (utils/PosixTz.h: EU, US,
          off, or manual +dstOffsetHours all year), set by applyTimeZone() at
          boot, on every save of the zone, and passed to configTzTime() on an
          NTP sync. Summer/winter time therefore changes by itself, offline too.
NTP sync: on boot (if WiFi client) and then self-healing — while the link is up
          and the clock is not yet valid, loop() re-queues a sync every 60 s
          until one succeeds. Manual sync: POST /sync_time (CSRF) → poll
          /api/time_sync_status. A blank ntpServer falls back to
          DEFAULT_NTP_SERVER.
Format:   Unix epoch uint32_t (seconds since 1970-01-01 UTC)

Migration note: a device whose RTC was set by older (local-time) firmware shows
a doubled offset until the next NTP sync rewrites the RTC in UTC.
```

---

## 10. Operating Modes

| Mode            | Description                                    | Sleep  |
|-----------------|------------------------------------------------|--------|
| `legacy`        | Original water logger (deep sleep per event)   | YES    |
| `continuous`    | Multi-sensor polling loop (FreeRTOS tasks)     | NO     |
| `hybrid`        | Water logger + environmental monitoring        | NO     |

Mode selected via `platform_config.json` → `"mode": "continuous"`.
Default on first boot: `"legacy"` (preserves existing behavior).

---

## 11. Hardware Constraints (ESP32-C3 Specific)

### D2 — Deep Sleep GPIO Wakeup: C3-Only Implementation

`configureWakeup()` in `RtcManager.cpp` uses `esp_deep_sleep_enable_gpio_wakeup()`,
which is available **only on ESP32-C3 and ESP32-S2** and accepts a pin bitmask.

On the original **ESP32 (dual-core Xtensa)**, GPIO wakeup from deep sleep requires
`esp_sleep_enable_ext0_wakeup()` (single pin) or `esp_sleep_enable_ext1_wakeup()`
(multiple pins via RTC domain), with a different API and different capable-pin constraints.

**Supported wakeup pins on ESP32-C3:** GPIO 0–5 only (RTC-capable pins).

> **Portability note:** If porting to ESP32 (non-C3), the wakeup configuration in
> `configureWakeup()` must be rewritten. The rest of the firmware is compatible.

| Board            | Wakeup API                              | Wake-capable pins |
|------------------|-----------------------------------------|-------------------|
| XIAO ESP32-C3    | `esp_deep_sleep_enable_gpio_wakeup()`   | GPIO 0–5          |
| ESP32-C3 SuperMini | `esp_deep_sleep_enable_gpio_wakeup()` | GPIO 0–5          |
| ESP32 (Xtensa)   | `esp_sleep_enable_ext0/ext1_wakeup()`  | RTC GPIO 0, 2, 4, 12–15, 25–27, 32–39 |

---

## 12. Pin Assignment Guide

### P1 — RTC (DS1302) Pins vs I2C Sensor Bus

The DS1302 uses a **bit-banged 3-wire protocol** (CE, IO, SCLK) implemented via
the `ThreeWire` library — it does **not** use the hardware I2C peripheral.

However, by default the firmware assigns the RTC to GPIO 5 (CE), 6 (IO), 7 (SCLK).
GPIO 6 and 7 are also the **default `Wire` I2C bus** on ESP32-C3 (SDA=8, SCL=9 per
Arduino-ESP32 defaults, but many I2C sensor configs use 6/7).

**Risk:** If an I2C sensor (BME280, ENS160, etc.) is configured with `sda=6, scl=7`,
the RTC bit-banging and I2C communication will conflict on the same pins.

**Recommended pin assignment for XIAO ESP32-C3:**

| Function         | GPIO | Notes |
|------------------|------|-------|
| FF Wake button   | 3    | Deep-sleep wake capable |
| PF Wake button   | 4    | Deep-sleep wake capable |
| WiFi trigger     | 2    | Deep-sleep wake capable |
| DS1302 CE        | 5    | Deep-sleep wake capable, safe for bit-bang |
| DS1302 IO        | 20   | USB-CDC RX — **only use when USB CDC is disabled** |
| DS1302 SCLK      | 21   | Flow sensor default — reassign if using RTC here |
| I2C SDA          | 6    | Use when RTC IO is NOT on GPIO 6 |
| I2C SCL          | 7    | Use when RTC SCLK is NOT on GPIO 7 |
| Flow sensor      | 21   | ISR-capable, non-wake |
| SD CS            | 10   | Boot strapping — safe after boot |

**Recommended `platform_config.json` for I2C + RTC coexistence:**

```json
{
  "sensors": [
    {
      "type": "bme280",
      "sda": 6,
      "scl": 7
    }
  ]
}
```

In `config.bin` hardware settings, set RTC pins to avoid 6/7:
- `pinRtcCE = 5`, `pinRtcIO = 20`, `pinRtcSCLK = 21`

> **Warning:** GPIO 20 and 21 are USB-CDC RX/TX on ESP32-C3. They can be used
> as general GPIO only when the USB CDC Serial is disabled (i.e., when you use
> hardware UART or the board is powered without USB connection). If you rely on
> USB Serial for debugging, do not use GPIO 20/21 for RTC.

### Pin Safety Matrix

| GPIO | Wake? | I2C? | UART? | Boot-strap? | Recommended Use |
|------|-------|------|-------|-------------|-----------------|
| 0    | ✅    | —    | —     | ⚠️ pull-up  | Button / wake   |
| 1    | ✅    | —    | —     | —           | Button / wake   |
| 2    | ✅    | —    | —     | ⚠️ pull-up  | WiFi trigger    |
| 3    | ✅    | —    | —     | —           | FF button       |
| 4    | ✅    | —    | —     | —           | PF button       |
| 5    | ✅    | —    | —     | —           | RTC CE          |
| 6    | ❌    | SDA  | —     | —           | I2C sensors     |
| 7    | ❌    | SCL  | —     | —           | I2C sensors     |
| 8    | ❌    | SDA* | —     | ⚠️ pull-up  | Alt I2C / GPIO  |
| 9    | ❌    | SCL* | —     | ⚠️ pull-up  | Alt I2C / GPIO  |
| 10   | ❌    | —    | —     | ⚠️ pull-up  | SD CS           |
| 20   | ❌    | —    | RX    | —           | USB-CDC / RTC IO|
| 21   | ❌    | —    | TX    | —           | Flow sensor     |

*GPIO 8/9 are the Arduino-ESP32 `Wire` defaults but have internal pull-ups that
may conflict with some I2C slaves — use with care.
