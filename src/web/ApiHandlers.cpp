#include "../core/LogRing.h"   // /api/log
#include "ApiHandlers.h"
#include "../managers/StorageManager.h"   // configFs(): settings live on LittleFS
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <WiFi.h>                      // WiFi scan/test (Pass 5 5.5 phase 1)
#include <time.h>                      // /api/backup created_at (Pass 5 5.7)
#include <freertos/task.h>
#include <new>                            // std::nothrow
#include <atomic>
#include <memory>                         // std::shared_ptr: /api/data reply state
#include "../pipeline/DataPipeline.h"
#include "../pipeline/AggregationEngine.h"
#include "../sensors/SensorManager.h"
#include "../export/ExportManager.h"
#include "../export/MqttExporter.h"
// Historical sensor data is persisted in the data log by StorageTask
// (see src/pipeline/LiveAggregator + src/storage/Datalog).  The file
// query/streaming endpoint that replaces JsonLogger lands with the
// Smart Dashboard rework (chunk F).  Until then, /api/data serves
// the in-memory ring buffer only — historical FS queries return 0 rows.
#include "../core/Globals.h"         // config, activeFS
#include "../core/ModuleRegistry.h"  // Pass 5 phase 3: /api/modules
#ifdef MODULE_FORECAST_ENABLED
#  include "../modules/ForecastModule.h"   // a fetch when the week strip wants the days
#endif
#include "IngestHandler.h"           // POST /api/ingest (FEATURE_REMOTE_NODES)
#ifdef FEATURE_REMOTE_NODES
#include "../sensors/RemoteIngest.h"
#include "../sensors/plugins/RemoteNodeSensor.h"
#include "../nodes/NodeCfgStore.h"   // per-node "cfg" in the status lists
#include "NodeCfgApi.h"              // /api/nodes/config, /api/nodes/handover
#include "NodeFwApi.h"               // /api/nodes/fw*, docs/NODE_OTA.md §2.3
#include "../nodes/NodeFwStore.h"    // nodeFwBegin()
#endif
#include "../espnow/EspNowIngest.h"   // GET/POST /api/espnow/* (FEATURE_ESPNOW_INGEST)
#include "KindleSkin.h"               // GET/POST /api/kindle/config
#include "KindleConfigJson.h"         // … field by field, the same table as the settings file
#include "FormArgs.h"                 // formArg / queryArg / formParam
#include "KindleSlotStore.h"           // GET/POST /api/kindle/slots
#include "KindlePkg.h"                 // /api/kindle/pkg*, docs/KINDLE_UPDATE.md
#include "KindleDashboard.h"           // kindleTrackTrends() after a places save
#include "../managers/ConfigManager.h" // saveConfig() after module update
#include "RateLimiter.h"               // Pass 7 rate-limit on mutating routes
#include "RequireAuth.h"               // R5: unified mutating-handler auth preamble
#include "../utils/JsonResponse.h"     // R9: sendJsonResponse helper
#include "DataReply.h"                 // /api/data, chunked
#include "ReplyPool.h"                 // /api/diag: the reply blocks
#include "../core/HeapBudget.h"        // WebUnit; /api/diag: the budget
#include "../alerts/AlertEngine.h"    // GET/POST /api/alerts, snooze, toasts
#include <Wire.h>                     // POST /api/i2c_scan
#include "../sensors/I2CBus.h"        // bus registry for /api/i2c_scan
// Forward-declared in Logger.ino — accessible here because this file is
// compiled in the same sketch scope.
#ifdef EXPORT_MQTT_ENABLED
extern MqttExporter* g_mqttExporter;
#endif
#include "../tasks/TaskManager.h"  // task handles for /api/diag
#include "../managers/OtaManager.h"
#include "../managers/WiFiManager.h"   // wifiReconnectConfigured() after a WiFi test
#include "../utils/MutexGuard.h"   // R19.D: guarded diagnostic-log read
#include "../core/EventLog.h"      // EVENT_LOG_PATH
#include "../core/SdCompat.h"      // sdSupportCompiledIn() for /api/diag
#include "../utils/JsonIO.h"
#include "../utils/JsonCopy.h"   // jsonCopy

// ---------------------------------------------------------------------------
// GET /api/data
//   from=    Unix timestamp (default: now - 86400)
//   to=      Unix timestamp (default: now)
//   sensor=  sensorId filter (optional)
//   metric=  metric filter (optional)
//   agg=     raw|1m|5m|1h|1d (default 5m)
//   mode=    raw|avg|min|max|lttb (default lttb)
//   limit=   max output points (default 500)
// ---------------------------------------------------------------------------
static void handleApiData(AsyncWebServerRequest* req) {
    // A unit of the heap budget (HeapBudget.h) before the reading copies are
    // made: they are the big allocations here. Held until the reply is out.
    WebUnit unit;
    if (!unit.ok()) { sendBusyResponse(req); return; }

    // THE SAME CLOCK THE READINGS WERE STAMPED WITH. This was millis()/1000,
    // which is not an epoch — so the defaults it computed could not match any
    // stored timestamp: `to` defaulted to a few thousand while every reading
    // carries ~1.7e9, and the `timestamp > toTs` filter below therefore
    // discarded all of them. Worse, `from` defaulted to now - 86400, which
    // underflows for the first 24 hours of uptime and asks for readings from
    // the year 2106 onwards. A request without an explicit `to` always came
    // back empty; the dashboard never noticed because every caller in www/js
    // sends both bounds from the browser's clock.
    // The system clock only, deliberately NOT pipelineNowEpoch(): its RTC leg
    // bit-bangs the DS1302, and this runs on the AsyncTCP task where a GET
    // should not be reaching for a shared three-wire bus. When the clock is
    // not set there is no epoch to reason about, so the default window is
    // opened all the way rather than closed onto a meaningless instant.
    const time_t   sysT     = time(nullptr);
    const bool     haveNow  = (sysT > 1000000000L);
    const uint32_t now      = haveNow ? (uint32_t)sysT : 0u;

    const String* fromArg = queryArg(req, "from");
    const String* toArg   = queryArg(req, "to");
    uint32_t fromTs = fromArg ? (uint32_t)fromArg->toInt()
                              : (now > 86400u ? now - 86400u : 0u);
    uint32_t toTs   = toArg   ? (uint32_t)toArg->toInt()
                              : (haveNow ? now : UINT32_MAX);

    // Copy filter strings to local buffers — AsyncWebParameter::value() is a
    // String whose c_str() may dangle after the param object is freed during
    // async response streaming.  (AUDIT 3.10)
    char sensorFilterBuf[33] = "";
    char metricFilterBuf[24] = "";
    if (const String* v = queryArg(req, "sensor")) {
        strncpy(sensorFilterBuf, v->c_str(),
                sizeof(sensorFilterBuf) - 1);
    }
    if (const String* v = queryArg(req, "metric")) {
        strncpy(metricFilterBuf, v->c_str(),
                sizeof(metricFilterBuf) - 1);
    }
    const char* sensorFilter = sensorFilterBuf[0] ? sensorFilterBuf : nullptr;
    const char* metricFilter = metricFilterBuf[0] ? metricFilterBuf : nullptr;

    const String* aggArg  = queryArg(req, "agg");
    const String* modeArg = queryArg(req, "mode");
    TimeBucket bucket = parseBucket(aggArg  ? aggArg->c_str()  : "5m");
    AggMode    mode   = parseMode(modeArg ? modeArg->c_str() : "lttb");
    // CM-2: parse + validate as a SIGNED long first.  Casting toInt() straight
    // to size_t turned a negative "limit" into a multi-GB value that the
    // `< 1` guard could never catch; validate the sign before the cast.
    const String* limitArg = queryArg(req, "limit");
    long limitRaw = limitArg ? limitArg->toInt() : 250;
    if (limitRaw < 1)   limitRaw = 250;
    if (limitRaw > 300) limitRaw = 300; // Cap to 300 to prevent OOM on ESP32-C3 (~24KB)
    size_t limit = (size_t)limitRaw;

    // --- Fetch raw data ---
    // Strategy: first try in-memory ring buffer (recent data),
    //           fall back to filesystem query for historical data.
    constexpr size_t MAX_RAW = 300;  // readings of the ring looked at

    // Slots given to the ring buffer. The split with the filesystem query is
    // moot while that path is disabled (see "chunk F" below, fsCount = 0), so
    // the ring gets the whole budget instead of leaving 100 slots reserved for
    // rows that never arrive. Restore a split when the CSV reader lands.
    //
    // NOTE: this bounds chart depth to MAX_RAW readings regardless of how deep
    // the ring itself is. A PSRAM-backed ring holds tens of thousands of
    // entries, but a single /api/data request still only sees the newest
    // MAX_RAW of them — roughly 2.5 min for a build emitting ~19 metrics every
    // 10 s. Serving hours in one request needs aggregation that accumulates
    // per bucket while scanning the ring, rather than materialising raw
    // readings into this array first; that is the same work chunk F implies
    // for the FS side and is deliberately not attempted here.
    constexpr size_t RING_SHARE = MAX_RAW;

    size_t ringCount = 0;
    size_t fsCount   = 0;

    // 1) Ring buffer (recent, in-memory): the window's readings of this
    //    sensor and metric, counted first so the copy is only as big as they
    //    are. A buffer for the whole window was 21 KB for every request, and
    //    the Overview asks for six sparklines at once while the browser is
    //    still fetching the page's scripts — on a C3 with ~40 KB free after
    //    boot that ran the heap out and the device panicked mid-page.
    //    The allocation is made between the two holds of the mutex, not inside
    //    one: ProcessingTask waits only 5 ms for it before dropping a reading,
    //    and malloc can wait on the heap's own lock. Readings pushed in
    //    between are newer; the copy keeps the newest `want`, as before.
    SensorReading* raw = nullptr;
    size_t want = 0;
    if (webDataMutex && xSemaphoreTake(webDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        want = webRingBuf.copyMatching(nullptr, 0, RING_SHARE, fromTs, toTs,
                                       sensorFilter, metricFilter, true);
        xSemaphoreGive(webDataMutex);
    }
    if (want > 0) {
        raw = new (std::nothrow) SensorReading[want];
        if (!raw) { sendBusyResponse(req); return; }   // the page asks once more
        if (xSemaphoreTake(webDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            ringCount = webRingBuf.copyMatching(raw, want, RING_SHARE, fromTs, toTs,
                                                sensorFilter, metricFilter);
            xSemaphoreGive(webDataMutex);
        }
    }

    // Copy agg/mode strings — c_str() pointers may dangle during async response (N21)
    char aggParamBuf[16]  = "5m";
    char modeParamBuf[16] = "lttb";
    if (const String* v = queryArg(req, "agg"))  { strncpy(aggParamBuf,  v->c_str(),  sizeof(aggParamBuf) - 1);  aggParamBuf[sizeof(aggParamBuf) - 1]   = '\0'; }
    if (const String* v = queryArg(req, "mode")) { strncpy(modeParamBuf, v->c_str(), sizeof(modeParamBuf) - 1); modeParamBuf[sizeof(modeParamBuf) - 1] = '\0'; }
    const char* aggParamStr  = aggParamBuf;
    const char* modeParamStr = modeParamBuf;

    // 2) Filesystem query — choose strategy based on whether ring has data:
    //    a) Ring is empty (historical query): use streaming aggregation (P1/3.1)
    //       — avoids materialising raw readings, saving ~40KB heap.
    //    b) Ring has data (recent query): use raw query + merge for ring+FS union.
    bool historicalPath = (ringCount == 0) &&
                          (mode != AGG_RAW) &&
                          (bucket != BUCKET_RAW);

    SensorReading* agg    = nullptr;
    size_t         aggCount = 0;
    bool           truncated = false;

    if (historicalPath && activeFS) {
        // FS-backed history is migrating to wide CSV — chunk F will land a
        // dedicated CSV-streaming endpoint.  Until then this path returns
        // zero historical rows; recent data still flows from the ring buffer.
        delete[] raw;
        raw = nullptr;
    } else {
        // FS query disabled until the wide-CSV reader ships (chunk F).
        fsCount = 0;
        // No more points than readings come out of the aggregation (each one
        // consumes at least one), so the output is sized by what was copied
        // rather than by `limit` — up to 21 KB for a handful of readings.
        const size_t outCap = ringCount + fsCount < limit ? ringCount + fsCount : limit;
        agg = new(std::nothrow) SensorReading[outCap + 1];
        if (!agg) {
            delete[] raw;
            sendBusyResponse(req);
            return;
        }

        size_t rawCount = ringCount + fsCount;
        // Report truncation when the ring hit its share too, not just when the
        // combined array filled. With RING_SHARE == MAX_RAW these coincide, but
        // stating both keeps the flag honest if the split is reintroduced —
        // otherwise the response claims completeness while the ring still holds
        // readings inside the requested range.
        truncated = (rawCount >= MAX_RAW) || (ringCount >= RING_SHARE);

        // Merge: insertion-sort by timestamp + dedup by (ts, sensorId, metric) (#4)
        if (fsCount > 0 && ringCount > 0) {
            for (size_t i = ringCount; i < rawCount; i++) {
                SensorReading tmp = raw[i];
                size_t j = i;
                while (j > 0 && raw[j-1].timestamp > tmp.timestamp) {
                    raw[j] = raw[j-1]; j--;
                }
                raw[j] = tmp;
            }
            size_t out = 0;
            for (size_t i = 0; i < rawCount; i++) {
                bool dup = (i > 0 &&
                            raw[i].timestamp == raw[i-1].timestamp &&
                            strcmp(raw[i].sensorId, raw[i-1].sensorId) == 0 &&
                            strcmp(raw[i].metric,   raw[i-1].metric)   == 0);
                if (!dup) { if (out != i) raw[out] = raw[i]; out++; }
            }
            rawCount = out;
        }

        if (rawCount > 0) {
            aggCount = AggregationEngine::aggregate(raw, rawCount,
                                                    agg, outCap,
                                                    bucket, mode, outCap);
        }
        delete[] raw;
        raw = nullptr;
    }

    // 4.3 — Warn when multiple metrics are mixed in one response without a filter
    bool multiMetricWarning = false;
    if (!metricFilter && aggCount > 1) {
        const char* firstMetric = agg[0].metric;
        for (size_t i = 1; i < aggCount; i++) {
            if (strcmp(agg[i].metric, firstMetric) != 0) {
                multiMetricWarning = true;
                break;
            }
        }
    }

    // --- Send the points as a chunked reply ---
    // A buffered reply held the whole JSON (~70 B a point, 21 KB at
    // limit=300) in one block until it was sent, and a fragmented C3 heap
    // often had no such block. Chunked, each piece is written straight into
    // the TCP send buffer as the window opens; what stays behind is the
    // points in 12 B each instead of a 72 B SensorReading.
    // More metric/unit pairs than KINDS is the question, not the heap: a 400,
    // since a 503 would be asked again and again.
    const bool tooManyKinds = DataReply::kindsOver(agg, aggCount);
    DataReply* rep = tooManyKinds ? nullptr : DataReply::make(agg, aggCount);
    delete[] agg;
    if (tooManyKinds) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"too many metrics; add metric= or sensor=\"}");
        return;
    }
    if (!rep) { sendBusyResponse(req); return; }
    rep->headLen = (size_t)snprintf(rep->head, sizeof(rep->head),
                     "{\"from\":%u,\"to\":%u,\"agg\":\"%s\",\"mode\":\"%s\","
                     "\"count\":%u,\"truncated\":%s%s,\"data\":[",
                     (unsigned)fromTs, (unsigned)toTs, aggParamStr, modeParamStr,
                     (unsigned)aggCount, truncated ? "true" : "false",
                     multiMetricWarning
                         ? ",\"warning\":\"multiple metrics in response; add metric= "
                           "param for single-series queries\"" : "");
    if (rep->headLen >= sizeof(rep->head)) rep->headLen = sizeof(rep->head) - 1;
    struct Held { DataReply* rep; WebUnit unit; ~Held() { delete rep; } };
    Held* h = new (std::nothrow) Held{rep, std::move(unit)};
    if (!h) { delete rep; sendBusyResponse(req); return; }
    std::shared_ptr<Held> st(h);
    AsyncWebServerResponse* response = req->beginChunkedResponse("application/json",
        [st](uint8_t* buf, size_t maxLen, size_t) -> size_t { return st->rep->fill(buf, maxLen); });
    if (!response) { sendBusyResponse(req); return; }
    req->send(response);
}

// ---------------------------------------------------------------------------
// GET /api/sparks?s=<sensor>:<metric>,...&from=&to=&limit=40
// ---------------------------------------------------------------------------
// The Overview's sparklines in one request, where it made one /api/data
// request per card (nine on a two-sensor Collector, each with its own
// connection and reply). Each series is what /api/data?agg=raw&mode=lttb
// gives for it, values only, in time order:
//   {"from":F,"to":T,"series":[{"sensor":"BME680","metric":"temperature",
//                               "v":[21.4,21.5,...]}, ...]}
// Series are read one at a time, so the heap holds one series' readings at
// once. A name with anything but letters, digits, '_', '-' or '.' is left
// out rather than echoed; the page asks /api/data for that one on its own.
static bool sparkName(const char* p, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++) {
        const char c = p[i];
        if (!isalnum((unsigned char)c) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

static void handleApiSparks(AsyncWebServerRequest* req) {
    WebUnit unit;
    if (!unit.ok()) { sendBusyResponse(req); return; }

    constexpr size_t MAX_SERIES = 12;
    constexpr size_t MAX_RAW    = 300;
    const String* sArg = queryArg(req, "s");
    if (!sArg || !sArg->length()) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"s= required\"}");
        return;
    }
    const time_t   sysT = time(nullptr);
    const uint32_t now  = sysT > 1000000000L ? (uint32_t)sysT : 0u;
    const String* fromArg = queryArg(req, "from");
    const String* toArg   = queryArg(req, "to");
    const uint32_t fromTs = fromArg ? (uint32_t)fromArg->toInt() : (now > 3600u ? now - 3600u : 0u);
    const uint32_t toTs   = toArg   ? (uint32_t)toArg->toInt()   : (now ? now : UINT32_MAX);
    const String* limitArg = queryArg(req, "limit");
    long limit = limitArg ? limitArg->toInt() : 40;
    if (limit < 2)   limit = 40;
    if (limit > 100) limit = 100;

    BlockPrint* p = new (std::nothrow) BlockPrint(SIZE_MAX, std::move(unit));
    if (!p) { sendBusyResponse(req); return; }
    std::shared_ptr<BlockPrint> pay(p);
    SensorReading* agg = new (std::nothrow) SensorReading[(size_t)limit + 1];
    if (!agg) { sendBusyResponse(req); return; }
    pay->printf("{\"from\":%u,\"to\":%u,\"series\":[", (unsigned)fromTs, (unsigned)toTs);

    const char* list = sArg->c_str();
    size_t series = 0;
    bool oom = false;
    while (*list && series < MAX_SERIES && !oom) {
        const char* end = strchr(list, ',');
        const size_t len = end ? (size_t)(end - list) : strlen(list);
        const char* colon = nullptr;
        for (size_t i = len; i-- > 0; ) if (list[i] == ':') { colon = list + i; break; }
        char sensor[sizeof(SensorReading::sensorId)] = "";
        char metric[sizeof(SensorReading::metric)]   = "";
        if (colon) {
            const size_t sl = (size_t)(colon - list), ml = len - sl - 1;
            if (sl < sizeof(sensor) && ml < sizeof(metric) &&
                sparkName(list, sl) && sparkName(colon + 1, ml)) {
                memcpy(sensor, list, sl);       sensor[sl] = '\0';
                memcpy(metric, colon + 1, ml);  metric[ml] = '\0';
            }
        }
        list += len + (end ? 1 : 0);
        if (!sensor[0]) continue;

        size_t want = 0, got = 0;
        if (webDataMutex && xSemaphoreTake(webDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            want = webRingBuf.copyMatching(nullptr, 0, MAX_RAW, fromTs, toTs, sensor, metric, true);
            xSemaphoreGive(webDataMutex);
        }
        size_t aggCount = 0;
        if (want) {
            SensorReading* raw = new (std::nothrow) SensorReading[want];
            if (!raw) { oom = true; break; }
            if (xSemaphoreTake(webDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                got = webRingBuf.copyMatching(raw, want, MAX_RAW, fromTs, toTs, sensor, metric);
                xSemaphoreGive(webDataMutex);
            }
            // The same call /api/data makes for agg=raw&mode=lttb&limit=N.
            const size_t outCap = got < (size_t)limit ? got : (size_t)limit;
            if (got) aggCount = AggregationEngine::aggregate(raw, got, agg, outCap,
                                                             BUCKET_RAW, AGG_LTTB, outCap);
            delete[] raw;
        }
        pay->printf("%s{\"sensor\":\"%s\",\"metric\":\"%s\",\"v\":[",
                    series ? "," : "", sensor, metric);
        for (size_t i = 0; i < aggCount; i++) {
            char v[16];
            snprintf(v, sizeof(v), "%.6g", agg[i].value);
            pay->printf("%s%s", i ? "," : "", v);
        }
        pay->print("]}");
        series++;
    }
    delete[] agg;
    pay->print("]}");
    if (oom || pay->buf.failed()) { sendBusyResponse(req); return; }
    pay->seal();
    if (!sendBlockPrint(req, pay, "application/json")) sendBusyResponse(req);
}

// ---------------------------------------------------------------------------
// GET /api/latest
//   Smart Dashboard polling endpoint.  Returns the most recent reading per
//   (sensorId, metric) tuple seen in the in-memory webRingBuf, plus the
//   sensor's display name from SensorManager.  Designed to be cheap enough
//   to poll every 60 s from the dashboard:
//   - single mutex acquire
//   - scan bounded by the newest MAX_RAW (500) readings of the ring, NOT by
//     the ring's own capacity — which is now a runtime value and, on a PSRAM
//     board, tens of thousands of entries — so the cost of this endpoint does
//     not grow with the ring. The scan is in place; only the ≤ 32 readings
//     it returns are copied.
//   - JsonDocument sized for ≤ 32 (sensor, metric) pairs
//
// Response shape:
//   { "ok": true, "ts": 1714900000,
//     "items": [
//       { "id": "env_indoor", "type": "bme280", "metric": "temperature",
//         "value": 22.5, "unit": "C", "ts": 1714900000, "q": 1 },
//       ...
//     ] }
// ---------------------------------------------------------------------------
static void handleApiLatest(AsyncWebServerRequest* req) {
    constexpr size_t MAX_RAW = 500;     // newest readings of the ring looked at
    // 32 unique pairs is well above the realistic device sensor count. Only
    // those are copied — the ring is scanned in place — where a copy of the
    // whole window took 36 KB of heap per request, more than a C3 has in one
    // block after boot.
    constexpr size_t MAX_PAIRS = 32;
    SensorReading* latest = new (std::nothrow) SensorReading[MAX_PAIRS];
    if (!latest) {
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }

    // Newest first, the first occurrence of each (id, metric).
    size_t nPairs = 0;
    if (webDataMutex && xSemaphoreTake(webDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        nPairs = webRingBuf.latestPerMetric(latest, MAX_PAIRS, MAX_RAW);
        xSemaphoreGive(webDataMutex);
    }

    JsonDocument doc;
    doc["ok"] = true;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    JsonArray arr = doc["items"].to<JsonArray>();
    for (size_t k = 0; k < nPairs; k++) {
        const SensorReading& r = latest[k];
        JsonObject o = arr.add<JsonObject>();
        o["id"]     = jsonCopy(r.sensorId);
        o["type"]   = jsonCopy(r.sensorType);
        o["metric"] = jsonCopy(r.metric);
        o["value"]  = r.value;
        o["unit"]   = jsonCopy(r.unit);
        o["ts"]     = r.timestamp;
        o["q"]      = (uint8_t)r.quality;
    }

    delete[] latest;
    // Streamed into one buffer of the final size, and 503 when the heap
    // cannot hold it: a String here, copied again by send(), went out as a
    // 200 with no body when either allocation failed (JsonResponse.h).
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// GET /api/sensors — list registered sensors + status
// ---------------------------------------------------------------------------
static void handleApiSensors(AsyncWebServerRequest* req) {
    JsonDocument doc;
    JsonArray arr = doc["sensors"].to<JsonArray>();
    sensorManager.toJson(arr);

    sendJsonResponse(req, doc);
}

#ifdef FEATURE_ESPNOW_INGEST
// ---------------------------------------------------------------------------
// GET /api/espnow/status — the battery nodes, and why one is not reporting
// ---------------------------------------------------------------------------
// The counters matter as much as the node list. "No readings are arriving" has
// several very different causes — wrong key, wrong channel, node not
// provisioned, frames arriving faster than the tick drains them — and they are
// indistinguishable from the outside without these.
static void handleEspnowStatus(AsyncWebServerRequest* req) {
    JsonDocument doc;

    // Read ONCE and used for both the count and the per-node flags below.
    // Asking twice would be harmless today, but computing the two from
    // different thresholds is what made the summary badge disagree with the
    // node list, so they share a value by construction.
    const uint8_t offlineIv = espnowGetOfflineIntervals();

    doc["pairing"]           = espnowPairingActive();
    doc["offline"]           = espnowOfflineCount();
    doc["warn"]              = espnowAnyBatteryWarn();
    // Shown on the settings form so the number in the input is the number the
    // device is actually using, rather than whatever was last typed.
    doc["offline_intervals"] = offlineIv;

    EspNowNode nodes[ESPNOW_MAX_NODES];
    const int n = espnowCopyNodes(nodes, ESPNOW_MAX_NODES);
    const uint32_t nowMs = millis();

    JsonArray arr = doc["nodes"].to<JsonArray>();
    for (int i = 0; i < n; i++) {
        const EspNowNode& e = nodes[i];
        JsonObject o = arr.add<JsonObject>();
        o["id"]        = jsonCopy(e.id);
        o["node_id"]   = e.nodeId;   // a number (check_json_char_arrays)
        o["interval"]  = e.intervalS;
        nodeCfgPutSummary(o, true, nullptr, e.nodeId);   // docs/NODE_CONFIG.md §7
        o["frames"]    = e.framesRx;
        o["dropped"]   = e.framesDropped;
        o["offline"]   = espnowNodeOffline(e, nowMs, offlineIv);

        char mac[18];
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5]);
        o["mac"] = mac;

        // Seconds, not a millis() stamp: the browser has no way to reconcile
        // the device's uptime clock with its own, and an age is what the page
        // actually displays.
        o["age_s"] = e.everSeen ? (uint32_t)((nowMs - e.lastSeenMs) / 1000u) : 0;
        o["seen"]  = e.everSeen;

        // rssi is 0 on Arduino core 2.x — IDF 4.4 hands the receive callback
        // no signal information at all. Sent as null rather than 0 so the page
        // can show "—" instead of a plausible-looking -0 dBm.
        if (e.rssi) o["rssi"] = e.rssi; else o["rssi"] = nullptr;

        // How far the node's clock has drifted from ours, in seconds, positive
        // when the node is behind. Null until it has reported with both clocks
        // set — which is not the same as zero, and a page that printed "0 s"
        // for "not measured yet" would be claiming a perfectly synchronised
        // node on a device that has no idea.
        int32_t skew = 0;
        if (espnowNodeSkew(e.nodeId, skew)) o["skew_s"] = skew;
        else                                o["skew_s"] = nullptr;

        if (e.lastMv) {
            o["mv"]      = e.lastMv;
            o["percent"] = batteryPercent(e.lastMv);
            const int16_t days = batteryDaysLeft(e.batt, e.lastMv);
            // -1 means the model refuses to answer — too little history, or a
            // slope inside the noise. Null, so the page prints a dash rather
            // than "-1 days".
            if (days >= 0) o["days"] = days; else o["days"] = nullptr;
            o["warn"] = espnowNodeBatteryWarn(e);
        } else {
            o["mv"] = nullptr; o["percent"] = nullptr;
            o["days"] = nullptr; o["warn"] = false;
        }
    }

    const EspNowIngestStats& s = espnowStats();
    JsonObject st = doc["stats"].to<JsonObject>();
    st["frames"]            = s.framesRx;
    st["malformed"]         = s.malformed;
    st["unknown_node"]      = s.unknownNode;
    st["replayed"]          = s.replayed;
    st["ring_full"]         = s.ringFull;
    st["history_collapsed"] = s.historyCollapsed;
    st["history_no_clock"]  = s.historyNoClock;
    st["history_refused"]   = s.historyRefused;
    st["acks"]              = s.acksSent;
    st["discover_seen"]     = s.discoverSeen;
    st["discover_bad_sig"]  = s.discoverBadSig;
    st["paired"]            = s.paired;

    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/espnow/pair — open the pairing window
// ---------------------------------------------------------------------------
// The thing this whole page exists for. Until it was written, the only way to
// adopt a second node was to power-cycle the collector: one with no nodes
// listens for two minutes at boot, and that was the entire provisioning
// interface.
static void handleEspnowPair(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF

    uint32_t seconds = ESPNOW_BOOT_PAIRING_S;
    if (const String* v = formArg(req, "seconds"))
        seconds = (uint32_t)v->toInt();
    // Bounded at both ends. Zero would close the window the click opened, and
    // a window left open for an hour is an hour in which any node holding the
    // shared key can join.
    if (seconds < 30)  seconds = 30;
    if (seconds > 600) seconds = 600;

    espnowBeginPairing(seconds);
    JsonDocument doc;
    doc["ok"] = true;
    doc["seconds"] = seconds;
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/espnow/node — rename a node, or change its wake interval
// ---------------------------------------------------------------------------
// The label becomes SensorReading::sensorId, so renaming a node renames the
// series it feeds. Worth knowing before doing it: history already stored under
// the old name stays under the old name.
static void handleEspnowNode(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;

    if (!req->hasParam("node_id", true)) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"missing node_id\"}");
        return;
    }
    const uint8_t id = (uint8_t)req->getParam("node_id", true)->value().toInt();

    EspNowNode nodes[ESPNOW_MAX_NODES];
    const int n = espnowCopyNodes(nodes, ESPNOW_MAX_NODES);
    const EspNowNode* found = nullptr;
    for (int i = 0; i < n; i++) if (nodes[i].nodeId == id) { found = &nodes[i]; break; }
    if (!found) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"no such node\"}");
        return;
    }

    char label[sizeof(found->id)];
    strncpy(label, found->id, sizeof(label) - 1);
    label[sizeof(label) - 1] = '\0';
    if (const String* arg = formArg(req, "label")) {
        const String& v = *arg;
        if (v.length() > 0) {
            strncpy(label, v.c_str(), sizeof(label) - 1);
            label[sizeof(label) - 1] = '\0';
        }
    }

    uint16_t interval = found->intervalS;
    if (const String* arg = formArg(req, "interval")) {
        const long v = arg->toInt();
        // 10 s is already an aggressive duty cycle for a cell; 18 hours is the
        // widest the 16-bit field on the wire can carry.
        if (v >= 10 && v <= 65535) interval = (uint16_t)v;
    }

    // add() updates an existing node rather than consuming a slot, so this is
    // an edit and not a second registration.
    if (!espnowAddNode(found->mac, id, label, interval)) {
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"update failed\"}");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// POST /api/espnow/add — provision a node by typing its MAC
// ---------------------------------------------------------------------------
// The escape hatch from pairing, and it is needed more often than it sounds.
// Pairing requires the node to be awake, in range and holding the right key at
// the moment somebody clicks a button — which is fine on a bench and awkward
// for a node already sealed in a box on a roof. Its MAC is printed on the
// module and never changes.
//
// The node still has to hold the shared key for anything it sends to decrypt,
// so this adds a slot and a peer, not trust: a wrong MAC produces a node that
// never reports, not one that reports someone else's readings.
static bool parseMac(const String& s, uint8_t out[6]) {
    // Accepts aa:bb:cc:dd:ee:ff, aa-bb-…, and aabbccddeeff — the three forms a
    // MAC is printed in — but nothing else. sscanf with %x would have taken
    // "0x1 2 3 4 5 6" and negative numbers as well.
    int n = 0;
    uint8_t nib = 0;
    bool half = false;
    for (size_t i = 0; i < s.length(); i++) {
        const char c = s[i];
        if (c == ':' || c == '-') {
            // A separator mid-byte means a short group ("aa:b:cc"), which is
            // ambiguous, not merely untidy.
            if (half) return false;
            continue;
        }
        uint8_t v;
        if      (c >= '0' && c <= '9') v = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (uint8_t)(c - 'A' + 10);
        else return false;

        if (!half) { nib = v; half = true; }
        else {
            if (n >= 6) return false;          // too long
            out[n++] = (uint8_t)((nib << 4) | v);
            half = false;
        }
    }
    return n == 6 && !half;
}

static void handleEspnowAdd(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;

    if (!req->hasParam("mac", true) || !req->hasParam("node_id", true)) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"mac and node_id are required\"}");
        return;
    }

    uint8_t mac[6];
    if (!parseMac(req->getParam("mac", true)->value(), mac)) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"malformed MAC address\"}");
        return;
    }

    // Refused rather than accepted-and-ignored. A multicast MAC (low bit of the
    // first octet) cannot be an ESP-NOW peer, and the all-zero address is what
    // an empty form field parses to if the digits are stripped.
    if (mac[0] & 0x01) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"that is a multicast address, not a device\"}");
        return;
    }
    bool allZero = true;
    for (int i = 0; i < 6; i++) if (mac[i]) { allZero = false; break; }
    if (allZero) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"00:00:00:00:00:00 is not a device\"}");
        return;
    }

    const long rawId = req->getParam("node_id", true)->value().toInt();
    // 0 is the wire's "unprovisioned" marker and 255 is reserved; the table
    // refuses both, but saying so here gives the form something to show.
    if (rawId < 1 || rawId > 254) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"node_id must be 1..254\"}");
        return;
    }
    const uint8_t id = (uint8_t)rawId;

    uint16_t interval = (uint16_t)ESPNOW_DEFAULT_INTERVAL_S;
    if (const String* arg = formArg(req, "interval")) {
        const long v = arg->toInt();
        if (v < 10 || v > 65535) {
            req->send(400, "application/json",
                      "{\"ok\":false,\"error\":\"interval must be 10..65535 s\"}");
            return;
        }
        interval = (uint16_t)v;
    }

    // Empty label means "let the table name it espnow-NN", which is what add()
    // does with a null. Passing "" would have been stored as an empty sensorId.
    const char* label = nullptr;
    String labelStr;
    if (const String* v = formArg(req, "label")) {
        labelStr = *v;
        if (labelStr.length() > 0) label = labelStr.c_str();
    }

    // A MAC already in the table under a DIFFERENT id would otherwise produce
    // two slots for one radio: add() keys on nodeId, so it would not notice.
    // The node would then be counted twice and one of the two entries could
    // never go anything but offline.
    {
        EspNowNode nodes[ESPNOW_MAX_NODES];
        const int n = espnowCopyNodes(nodes, ESPNOW_MAX_NODES);
        for (int i = 0; i < n; i++) {
            if (nodes[i].nodeId != id && memcmp(nodes[i].mac, mac, 6) == 0) {
                req->send(409, "application/json",
                          "{\"ok\":false,\"error\":\"that MAC is already node "
                          "with another id — forget it first\"}");
                return;
            }
        }
    }

    if (!espnowAddNode(mac, id, label, interval)) {
        req->send(507, "application/json",
                  "{\"ok\":false,\"error\":\"the node table is full\"}");
        return;
    }

    JsonDocument doc;
    doc["ok"]       = true;
    doc["node_id"]  = id;
    doc["interval"] = interval;
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/espnow/config — settings that belong to the radio, not to a node
// ---------------------------------------------------------------------------
static void handleEspnowConfig(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;

    if (!req->hasParam("offline_intervals", true)) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"nothing to set\"}");
        return;
    }

    const long v = req->getParam("offline_intervals", true)->value().toInt();
    // 0 is legal and means "use the built-in default"; the range is refused
    // rather than clamped, so a typed 200 comes back as an error instead of
    // silently becoming 60.
    //
    // THE RANGE AND THE PERSIST FAILURE ARE DIFFERENT ANSWERS. Both used to come
    // back as "must be 0 or 3..60", which told somebody whose flash was full to
    // go and check a number that was already correct. The setter still
    // range-checks too — it is the function that writes flash, and it is not
    // this handler's business to be the only guard.
    if (v < 0 || v > 255 ||
        (v != 0 && (v < ESPNOW_OFFLINE_INTERVALS_MIN ||
                    v > ESPNOW_OFFLINE_INTERVALS_MAX))) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "{\"ok\":false,\"error\":\"offline_intervals must be 0 (default) "
                 "or %d..%d\"}",
                 ESPNOW_OFFLINE_INTERVALS_MIN, ESPNOW_OFFLINE_INTERVALS_MAX);
        req->send(400, "application/json", msg);
        return;
    }
    if (!espnowSetOfflineIntervals((uint8_t)v)) {
        req->send(500, "application/json",
                  "{\"ok\":false,\"error\":\"could not save the threshold\"}");
        return;
    }

    JsonDocument doc;
    doc["ok"] = true;
    // The EFFECTIVE value, not the stored one: a posted 0 comes back as the
    // built-in default, so the form shows what the device will actually use.
    doc["offline_intervals"] = espnowGetOfflineIntervals();
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/espnow/forget — drop a node's radio peer and its slot
// ---------------------------------------------------------------------------
static void handleEspnowForget(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;

    if (!req->hasParam("node_id", true)) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"missing node_id\"}");
        return;
    }
    const uint8_t id = (uint8_t)req->getParam("node_id", true)->value().toInt();
    if (!espnowRemoveNode(id)) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"no such node\"}");
        return;
    }
    // Its config goes with it: a node paired again later under the same id
    // is a new node, and must not be handed the old one's sensors.
    nodeCfgForget(true, nullptr, id);
    req->send(200, "application/json", "{\"ok\":true}");
}
#endif  // FEATURE_ESPNOW_INGEST

#ifdef FEATURE_REMOTE_NODES
// ---------------------------------------------------------------------------
// GET /api/remote/status — the HTTP nodes posting to /api/ingest
// ---------------------------------------------------------------------------
// The mailbox is the only record of these. Unlike an ESP-NOW node there is no
// provisioning table: a node exists because it posted, and it is listed until
// its slots are recycled. So this endpoint reports what arrived and how long
// ago, and nothing about what was configured.
//
// THE STALENESS THRESHOLD MATCHES RemoteNodeSensor'S DEFAULT, deliberately.
// The plugin treats a reading older than ten minutes as QUALITY_ERROR; a page
// that called the same node offline after three would contradict the dashboard
// it sits next to — readings still flowing in, the settings page saying the
// node is down. A node whose plugin is configured with its own
// `stale_after_ms` will disagree with this figure, which is why the age is
// reported alongside the verdict rather than instead of it.
// (REMOTE_STATUS_STALE_MS is in IngestHandler.h: the handover shares it.)

static void handleApiRemoteStatus(AsyncWebServerRequest* req) {
    // Sixteen is every metric a node can send: nodecfg's twelve plus an
    // ESP-NOW node's three battery metrics. On the heap for this request
    // only: ~1.2 KB is too much for the AsyncTCP worker's stack, and too much
    // to keep for good in RAM for a page that is rarely open.
    static constexpr int MAX_NODE_READINGS = 16;
    SensorReading* readings = new (std::nothrow) SensorReading[MAX_NODE_READINGS];
    if (!readings) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    JsonDocument doc;
    JsonArray nodesArr = doc["nodes"].to<JsonArray>();

    const int count = remoteIngest.nodeCount();
    for (int i = 0; i < count; i++) {
        // MAX_NODE_ID, not an arbitrary 32: the mailbox clamps ids to sixteen
        // characters plus a terminator, and a larger buffer here only invites
        // the reader to think longer ids survive.
        char nodeId[RemoteIngest::MAX_NODE_ID] = {0};
        if (!remoteIngest.nodeIdAt(i, nodeId, sizeof(nodeId))) continue;

        JsonObject n = nodesArr.add<JsonObject>();
        n["id"] = nodeId;
        nodeCfgPutSummary(n, false, nodeId, 0);   // docs/NODE_CONFIG.md §7
        // No `remote` sensor drains it: it posts, and nothing is recorded.
        if (!remoteIngest.isHeard(nodeId)) n["no_sensor"] = true;

        // UINT32_MAX means "never heard from", which is not an age. Sent as
        // null so the page prints a dash instead of forty-nine days.
        const uint32_t ageMs = remoteIngest.ageMsForNode(nodeId);
        const bool     seen  = (ageMs != UINT32_MAX);
        if (seen) n["age_ms"] = ageMs; else n["age_ms"] = nullptr;
        n["online"] = seen && (ageMs < REMOTE_STATUS_STALE_MS);

        const int mCount = remoteIngest.peekLatest(nodeId, readings, MAX_NODE_READINGS,
                                                   REMOTE_STATUS_STALE_MS);
        JsonArray mArr = n["metrics"].to<JsonArray>();
        for (int m = 0; m < mCount; m++) {
            JsonObject mObj = mArr.add<JsonObject>();
            mObj["metric"] = jsonCopy(readings[m].metric);
            mObj["value"]  = readings[m].value;
            mObj["unit"]   = jsonCopy(readings[m].unit);
            // Per-metric, because a node can go on reporting temperature after
            // its humidity sensor has stopped, and one aggregate freshness
            // figure for the node would hide that.
            mObj["stale"]  = (readings[m].quality == QUALITY_ERROR);
            mObj["ts"]     = readings[m].timestamp;
        }
    }
    delete[] readings;
    sendJsonResponse(req, doc);
}
#endif

#ifdef FEATURE_KINDLE_DASHBOARD
// ---------------------------------------------------------------------------
// GET /api/kindle/config — how the e-ink dashboard is drawn
// POST /api/kindle/config — change it
// ---------------------------------------------------------------------------
// The page itself has no settings interface and never will: it is served to a
// reader with no JavaScript and a five-way pad, and a form there would be a
// worse version of the one that already exists here. So the browser configures
// it and the reader displays it.
//
// What is settable and what is not is argued in KindleSkin.h. Briefly: the
// choices with no single right answer are here; the sizes and greys that were
// measured are not.
static void handleKindleConfigGet(AsyncWebServerRequest* req) {
    KindleConfig k = config.kindle;
    kdSkinClamp(k);
    JsonDocument doc;
    kdConfigToApi(k, doc.to<JsonObject>());
    sendJsonResponse(req, doc);
}

static void handleKindleConfigPost(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF

    KindleConfig k = config.kindle;
    kdConfigFromForm(k, formParam, req);

    // Clamped before it is stored, so an out-of-range value never reaches the
    // renderer even by way of a config.bin somebody edited by hand. This is
    // also what filters the font list and what falls back to the base stack
    // when a custom face is left with nothing to name — both used to live
    // here, where the settings-import path could not reach them.
    kdSkinClamp(k);

    // The week strip taking the forecast needs the days, which OpenWeatherMap
    // only fetches on request (ForecastModule::_fetchOwmOutlook): fetch them
    // now rather than leave the calendar up until the next poll.
    const bool wantDays = (k.weekStyle & KWEEK_FORECAST) &&
                          !(config.kindle.weekStyle & KWEEK_FORECAST);
    config.kindle = k;
#ifdef MODULE_FORECAST_ENABLED
    if (wantDays) {
        uint32_t waitS = 0;
        forecastModule.requestRefresh(millis(), waitS);
    }
#else
    (void)wantDays;
#endif
    if (!saveConfig()) {
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"save failed\"}");
        return;
    }
    // No reload of anything: the dashboard reads config.kindle each time it
    // renders, so the next repaint on the reader is the new page. Only the
    // series the trend ring keeps follow: the chart's lines and the two
    // sensors are chosen here.
    kindleTrackTrends();
    req->send(200, "application/json", "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// GET  /api/kindle/slots — what is in each of the eleven places
// POST /api/kindle/slots — replace the whole layout
// ---------------------------------------------------------------------------
// A WHOLE-LAYOUT REPLACE, not per-place edits. Eleven short records is a small
// payload, the editor holds all of them on screen at once anyway, and an
// endpoint that wrote one place at a time could leave the device holding half
// an edit — a headline pointing at a sensor the grid below it no longer shares.
//
// THE PLACES ARE DESCRIBED IN THE RESPONSE, generated from the firmware's own
// enum. The form has to name them somewhere, and deriving that list here means
// a place added later appears in the editor without anyone remembering to add
// it in two codebases.
static void kdSlotsBusy(AsyncWebServerRequest* req) {
    req->send(503, "application/json", "{\"ok\":false,\"error\":\"places not read yet, try again\"}");
}

static void handleKindleSlotsGet(AsyncWebServerRequest* req) {
    // THE THIRD CONSUMER OF kdT(), and the one that was reading whatever the
    // last /kindle request left behind. kdSlotLabel() and the two group
    // headings pick their language from one ambient value now, so an editor
    // opened before anything had rendered the dashboard showed "TEMP" and
    // "OUTSIDE" while the page and the panel both drew "ТЕМП" and "НАВЪН" —
    // and a Kindle polling /kindle/data flipped it back on the next reload
    // with nobody touching anything.
    kdLangBegin(config.kindle.lang);

    // The places on the card, or an error — never the built-in ones in their
    // stead: the editor would show them, and one Save would make them real.
    if (!kindleSlotsReady()) { kdSlotsBusy(req); return; }

    JsonDocument doc;
    const KindleZones& zones = kdSlots();

    JsonObject zo = doc["zones"].to<JsonObject>();
    for (int i = 0; i < KZ_COUNT; i++) {
        const KindleSlot& s = zones.z[i];
        JsonObject o = zo[kdZoneKey((uint8_t)i)].to<JsonObject>();
        o["sensor"]   = jsonCopy(s.sensorId);
        o["metric"]   = jsonCopy(s.metric);
        o["label"]    = jsonCopy(s.label);                 // "" means "use the default"
        o["shown"]    = kdSlotLabel(s);          // what will actually be drawn
        o["flags"]    = s.flags;
        o["decimals"] = s.decimals;
        o["ink"]      = s.ink;
    }

    // The layout itself, so the editor can lay its cards out the way the page
    // does rather than carrying a second, drifting copy of the design. `group`
    // is which block a place sits in and `role` is what it does there; both are
    // strings because a number here would have to be kept in step by hand.
    JsonArray order = doc["order"].to<JsonArray>();
    for (int i = 0; i < KZ_COUNT; i++) {
        JsonObject o = order.add<JsonObject>();
        o["key"]   = kdZoneKey((uint8_t)i);
        o["group"] = kdZoneIsIndoor((uint8_t)i) ? "indoor" : "outdoor";
        o["role"]  = (i == KZ_HERO) ? "hero"
                   : (i == KZ_BIG)  ? "big"
                   : kdZoneIsGrid((uint8_t)i) ? "grid" : "indoor";
    }

    doc["group_out"]  = kdGroupOutLabel(zones);
    doc["group_in"]   = kdGroupInLabel(zones);
    doc["group_out_set"] = jsonCopy(zones.groupOut);      // "" = showing the built-in
    doc["group_in_set"]  = jsonCopy(zones.groupIn);

    // The grey levels, generated from the firmware's own enum so a level added
    // later appears in the form without anyone remembering to add it twice.
    JsonArray inks = doc["inks"].to<JsonArray>();
    for (uint8_t i = 0; i < KINK_COUNT; i++) {
        JsonObject o = inks.add<JsonObject>();
        o["id"]  = i;
        o["css"] = kdInkCss(i);
    }
    doc["grid_cols"] = KZ_GRID_COLS;

    // The place flags (KSLOTF_*) are not sent: they are fixed bits the page
    // carries itself — www/js/kindle.js, kdFlags — and every byte of this
    // handler is a byte of the C3 build, which has none to spare.
    doc["auto_decimals"] = KSLOT_DECIMALS_AUTO;

    sendJsonResponse(req, doc);
}

static void handleKindleSlotsPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    if (!requireMutatingAuth(req)) return;
    if (!kindleSlotsReady()) { kdSlotsBusy(req); return; }

    JsonDocument doc;
    if (deserializeJson(doc, (const char*)data, len) != DeserializationError::Ok) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"bad JSON\"}");
        return;
    }
    JsonObjectConst zin = doc["zones"].as<JsonObjectConst>();
    if (zin.isNull()) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"expected a zones object\"}");
        return;
    }

    // Built in full BEFORE anything is stored. A layout assembled straight into
    // kdSlots() would leave the dashboard drawing a half-applied page if the
    // save then failed.
    KindleZones fresh;
    fresh.clear();
    strncpy(fresh.groupOut, doc["group_out"] | "", sizeof(fresh.groupOut) - 1);
    strncpy(fresh.groupIn,  doc["group_in"]  | "", sizeof(fresh.groupIn)  - 1);

    int filled = 0, dropped = 0;
    for (JsonPairConst kv : zin) {
        const uint8_t z = kdZoneFromKey(kv.key().c_str());
        if (z >= KZ_COUNT) { dropped++; continue; }   // not a place we have
        JsonObjectConst o = kv.value().as<JsonObjectConst>();
        if (o.isNull()) continue;                     // an explicit null empties it

        KindleSlot& s = fresh.z[z];
        s = KindleSlot{};
        strncpy(s.sensorId, o["sensor"] | "", sizeof(s.sensorId) - 1);
        strncpy(s.metric,   o["metric"] | "", sizeof(s.metric)   - 1);
        strncpy(s.label,    o["label"]  | "", sizeof(s.label)    - 1);
        s.decimals = (uint8_t)(o["decimals"] | (int)KSLOT_DECIMALS_AUTO);
        s.flags    = (uint8_t)(o["flags"]    | (int)KSLOTF_UNIT);
        s.ink      = (uint8_t)(o["ink"]      | (int)KINK_BLACK);
        // Half-filled is empty, not an error: the editor sends every place on
        // every save, and the ones the reader left blank arrive as blanks.
        if (!s.used()) { s = KindleSlot{}; continue; }
        filled++;
    }
    kdZonesClamp(fresh);

    if (!configFs()) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"no filesystem\"}");
        return;
    }
    if (!kdSlotsSave(*configFs(), fresh)) {
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"save failed\"}");
        return;
    }

    // Only now, after the write that makes it survive a reboot.
    kdSlotsSet(fresh);
    kindleTrackTrends();   // a place's "24 h line" may have changed

    JsonDocument res;
    res["ok"]      = true;
    res["count"]   = filled;
    res["dropped"] = dropped;   // named so an editor can say what was refused
    sendJsonResponse(req, res);
}
#endif  // FEATURE_KINDLE_DASHBOARD

// ---------------------------------------------------------------------------
// GET /api/diag — FreeRTOS diagnostics: heap, queues, task stack HWMs, drops
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// GET /api/log — the serial log from the RTC ring (LogRing.h): the previous
// boot's tail (a crash's last lines), then this boot's, as text/plain.
// Sent straight from the ring in pieces, without a copy on the heap.
// ---------------------------------------------------------------------------
static void handleApiLog(AsyncWebServerRequest* req) {
    const LogRingView v = logRingView();
    AsyncWebServerResponse* res = req->beginResponse(
        "text/plain; charset=utf-8", v.size,
        [v](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            return logRingRead(v, index, buf, maxLen);
        });
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

static void handleApiDiag(AsyncWebServerRequest* req) {
    JsonDocument doc;

    // Heap (legacy top-level fields kept for backwards compat)
    doc["free_heap"]     = (uint32_t)ESP.getFreeHeap();
    doc["min_free_heap"] = (uint32_t)ESP.getMinFreeHeap();
    doc["queue_drops"]   = (uint32_t)g_queueDrops;
    doc["log_bytes"]     = (uint32_t)logRingView().size;
    doc["export_skips"]  = g_exportSkips.load();

    // R19.A — heap sub-object (snapshot all values once for consistency)
    {
        uint32_t fr = ESP.getFreeHeap();
        uint32_t mn = ESP.getMinFreeHeap();
        uint32_t lg = ESP.getMaxAllocHeap();
        JsonObject heap = doc["heap"].to<JsonObject>();
        heap["free"]         = fr;
        heap["min"]          = mn;
        heap["largestBlock"] = lg;
        int pct = (fr > 0) ? (int)(100 - (100ULL * lg) / fr) : 0;
        if (pct < 0) pct = 0;
        heap["fragPct"] = pct;
    }

    // Queues
    // PSRAM + ring-buffer state. First stop when the dashboard shows less
    // history than expected: "size" of 0 on a board that has PSRAM fitted
    // almost always means the build is compiled for the wrong SPI mode
    // (octal parts need board_build.arduino.memory_type = qio_opi), and the
    // ring then silently falls back to the small internal-RAM budget.
    // The heap budget (HeapBudget.h) and the reply blocks (ReplyPool.h):
    // how often a reply was refused, how long TLS jobs waited, and whether
    // the pool ever ran dry. tools/webstress.py reads these.
    {
        const HeapBudgetStats b = heapBudgetStats();
        JsonObject hb = doc["budget"].to<JsonObject>();
        hb["enabled"]       = b.enabled;
        hb["units"]         = b.total;
        hb["used"]          = b.used;
        hb["web_refused"]   = b.webRefused;
        hb["heavy_runs"]    = b.heavyRuns;
        hb["heavy_forced"]  = b.heavyForced;
        hb["heavy_wait_max_ms"] = b.heavyWaitMaxMs;
        const ReplyPoolStats rp = replyPoolStats();
        JsonObject pool = doc["reply_pool"].to<JsonObject>();
        pool["blocks"]      = rp.blocks;
        pool["free"]        = rp.free;
        pool["min_free"]    = rp.minFree;
        pool["heap_blocks"] = rp.heapBlocks;
    }
    {
        JsonObject psram = doc["psram"].to<JsonObject>();
        psram["size"] = (uint32_t)ESP.getPsramSize();
        psram["free"] = (uint32_t)ESP.getFreePsram();

        JsonObject ring = doc["ring"].to<JsonObject>();
        ring["capacity"] = (uint32_t)webRingBuf.capacity();
        ring["used"]     = (uint32_t)webRingBuf.size();
        ring["bytes"]    = (uint32_t)webRingBuf.bytes();
#if RING_COMPACT
        ring["compact"]   = true;
        ring["key_evictions"] = webRingBuf.keyEvictions();
#endif
        ring["psram"]    = webRingBuf.isPsram();
    }

    // I2C bus state — which controllers this chip has and which the current
    // sensor config actually brought up. The first thing to check when a
    // sensor on a second bus reports "not found": an unconfigured bus 1 means
    // no sensor claimed it, and a bus count of 1 means the chip cannot have it.
    {
        JsonObject i2c = doc["i2c"].to<JsonObject>();
        i2c["controllers"] = I2CBus::hardwareBusCount();
        JsonArray buses = i2c["buses"].to<JsonArray>();
        for (uint8_t b = 0; b < I2CBus::hardwareBusCount(); b++) {
            JsonObject o = buses.add<JsonObject>();
            o["bus"] = b;
            o["up"]  = I2CBus::isConfigured(b);
            if (I2CBus::isConfigured(b)) {
                o["sda"] = I2CBus::sdaOf(b);
                o["scl"] = I2CBus::sclOf(b);
            }
        }
    }

    JsonObject queues = doc["queues"].to<JsonObject>();
    if (sensorQueue) {
        JsonObject q = queues["sensor"].to<JsonObject>();
        q["waiting"] = (uint32_t)uxQueueMessagesWaiting(sensorQueue);
        q["spaces"]  = (uint32_t)uxQueueSpacesAvailable(sensorQueue);
    }
    if (storageQueue) {
        JsonObject q = queues["storage"].to<JsonObject>();
        q["waiting"] = (uint32_t)uxQueueMessagesWaiting(storageQueue);
        q["spaces"]  = (uint32_t)uxQueueSpacesAvailable(storageQueue);
    }
    if (exportQueue) {
        JsonObject q = queues["export"].to<JsonObject>();
        q["waiting"] = (uint32_t)uxQueueMessagesWaiting(exportQueue);
        q["spaces"]  = (uint32_t)uxQueueSpacesAvailable(exportQueue);
    }

    // Task stack high-water marks (words remaining before overflow)
    JsonObject tasks = doc["tasks"].to<JsonObject>();
    if (TaskManager::hSensor)
        tasks["SensorTask"]     = (uint32_t)uxTaskGetStackHighWaterMark(TaskManager::hSensor);
    if (TaskManager::hSlowSensor)
        tasks["SlowSensorTask"] = (uint32_t)uxTaskGetStackHighWaterMark(TaskManager::hSlowSensor);
    if (TaskManager::hProcess)
        tasks["ProcessTask"]    = (uint32_t)uxTaskGetStackHighWaterMark(TaskManager::hProcess);
    if (TaskManager::hStorage)
        tasks["StorageTask"]    = (uint32_t)uxTaskGetStackHighWaterMark(TaskManager::hStorage);
    if (TaskManager::hExport)
        tasks["ExportTask"]     = (uint32_t)uxTaskGetStackHighWaterMark(TaskManager::hExport);
    // R19.B — camelCase aliases (value = words remaining; ×4 → bytes on 32-bit)
    auto stackWords = [](TaskHandle_t h) -> uint32_t {
        return h ? (uint32_t)uxTaskGetStackHighWaterMark(h) : 0;
    };
    tasks["sensor"]     = stackWords(TaskManager::hSensor);
    if (TaskManager::hSlowSensor)   // only started for a blocking sensor
        tasks["slowSensor"] = stackWords(TaskManager::hSlowSensor);
    tasks["process"]    = stackWords(TaskManager::hProcess);
    tasks["storage"]    = stackWords(TaskManager::hStorage);
    tasks["export"]     = stackWords(TaskManager::hExport);

    // R19.C — drop and reset counters
    {
        JsonObject c = doc["counters"].to<JsonObject>();
        c["queueDrops"]    = (uint32_t)g_queueDrops;
        c["ringPushDrops"] = g_ringPushDrops.load();
        c["exportSkips"]   = g_exportSkips.load();
        c["resets"]        = (uint32_t)g_consecutiveResets;
    }

    // Storage. sd_supported vs sd_available is the distinction that is
    // otherwise invisible: "no card fitted" and "this firmware was built
    // without SD support at all" both end up serving LittleFS, and only this
    // field tells them apart. Without it, a build with FEATURE_SD_STORAGE off
    // looks exactly like a broken card reader.
    {
        JsonObject st = doc["storage"].to<JsonObject>();
        st["sd_supported"] = sdSupportCompiledIn();
        st["sd_available"] = sdAvailable;
        st["littlefs"]     = littleFsAvailable;
        st["view"]         = currentStorageView;
    }

    // OTA rollback info
    JsonObject ota = doc["ota"].to<JsonObject>();
    ota["running"]          = OtaManager::runningPartitionLabel();
    ota["previous"]         = OtaManager::previousPartitionLabel();
    ota["pending_verify"]   = OtaManager::isPendingVerify();
    ota["rollback_capable"] = OtaManager::isRollbackCapable();

    // uptime + network.ip for the failsafe banner (and general observability)
    doc["uptime"] = (uint32_t)(millis() / 1000UL);
    {
        JsonObject net = doc["network"].to<JsonObject>();
        net["ip"] = wifiConnectedAsClient ? WiFi.localIP().toString()
                                          : WiFi.softAPIP().toString();
        net["txPower"] = (int)WiFi.getTxPower();   // quarter-dBm, as applied
    }

    // R19.D — tail of the diagnostic log (last ≤24 lines: a requested restart
    // leaves two, its cause and the boot after it).
    // The JSON key stays `resetLog`: it is what the failsafe page and every
    // saved diagnostic bundle already read, and renaming a field to match a
    // filename would break those for nothing.
    JsonArray rl = doc["resetLog"].to<JsonArray>();
    fs::FS* lfs = configFs();   // where EventLog writes (EventLog.cpp logFs())
    if (lfs && fsMutex) {
        MutexGuard g(fsMutex, pdMS_TO_TICKS(1000));
        if (g.isLocked() && lfs->exists(EVENT_LOG_PATH)) {
            File f = lfs->open(EVENT_LOG_PATH, FILE_READ);
            if (f && f.size() <= 8 * 1024) {
                String buf = f.readString();
                f.close();
                // Tail: keep only the last 24 lines
                int newlines = 0;
                for (int i = (int)buf.length() - 1; i >= 0; i--) {
                    if (buf[i] == '\n') newlines++;
                    if (newlines > 24) { buf = buf.substring(i + 1); break; }
                }
                int start = 0;
                for (int i = 0; i < (int)buf.length(); i++) {
                    if (buf[i] == '\n') {
                        String line = buf.substring(start, i);
                        line.trim();
                        if (line.length() > 0) rl.add(line);
                        start = i + 1;
                    }
                }
                if (start < (int)buf.length()) {
                    String line = buf.substring(start);
                    line.trim();
                    if (line.length() > 0) rl.add(line);
                }
            } else if (f) {
                f.close();
            }
        }
    }

    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// GET /api/sensors/read_now?id=<sensorId>
//   Immediately reads a single non-blocking sensor and returns the values.
//   Blocking sensors (UART / HC-SR04 / Wind) are rejected with 400.
//   Uses wireMutex to avoid bus conflicts with the SensorTask.
// ---------------------------------------------------------------------------
static void handleApiSensorReadNow(AsyncWebServerRequest* req) {
    if (!req->hasArg("id")) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"missing id param\"}");
        return;
    }
    String id = req->arg("id");
    ISensor* s = sensorManager.getById(id.c_str());
    if (!s) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"sensor not found\"}");
        return;
    }
    if (!s->isEnabled()) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"sensor is disabled\"}");
        return;
    }
    if (s->isBlocking()) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"blocking sensor — use scheduled reads\"}");
        return;
    }

    // As many as a tick may take, on the heap for this request only (as in
    // handleApiRemoteStatus): too much for the AsyncTCP worker's stack.
    SensorReading* readings = new (std::nothrow) SensorReading[SensorManager::MAX_METRICS_PER_TICK];
    if (!readings) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    bool tookMutex = false;
    if (wireMutex) {
        tookMutex = (xSemaphoreTake(wireMutex, pdMS_TO_TICKS(300)) == pdTRUE);
    }
    int n;
#ifdef FEATURE_REMOTE_NODES
    // A remote sensor's readAll() drains the node's queued history, which
    // this reply would show once and storage would never see.
    if (strcmp(s->getType(), "remote") == 0)
        n = static_cast<RemoteNodeSensor*>(s)->readLatest(readings, SensorManager::MAX_METRICS_PER_TICK);
    else
#endif
        n = s->readAll(readings, SensorManager::MAX_METRICS_PER_TICK);
    if (tookMutex) xSemaphoreGive(wireMutex);

    if (n <= 0) {
        delete[] readings;
        s->incErrorCount();
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"read failed\"}");
        return;
    }

    JsonDocument doc;
    doc["id"]   = s->getId();
    doc["type"] = s->getType();
    JsonArray arr = doc["readings"].to<JsonArray>();
    for (int i = 0; i < n; i++) {
        JsonObject r = arr.add<JsonObject>();
        r["metric"] = jsonCopy(readings[i].metric);
        r["value"]  = readings[i].value;
        r["unit"]   = jsonCopy(readings[i].unit);
    }
    delete[] readings;
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/mqtt/ha_discovery — trigger HA MQTT discovery payloads on demand
// ---------------------------------------------------------------------------
static void handleMqttHaDiscovery(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF
#ifdef EXPORT_MQTT_ENABLED
    if (!g_mqttExporter) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"mqtt not initialised\"}");
        return;
    }
    // ExportTask publishes them: connecting to a broker that does not answer
    // takes seconds, and this is the web server's own task.
    if (!g_mqttExporter->requestHaDiscovery()) {
        req->send(409, "application/json", "{\"ok\":false,\"error\":\"mqtt or ha_discovery is off\"}");
        return;
    }
    req->send(202, "application/json", "{\"ok\":true,\"queued\":true}");
#else
    req->send(404, "application/json", "{\"ok\":false,\"error\":\"mqtt not compiled\"}");
#endif
}

// ---------------------------------------------------------------------------
// GET /api/ota/status — OTA rollback status
// ---------------------------------------------------------------------------
static void handleOtaStatus(AsyncWebServerRequest* req) {
    JsonDocument doc;
    doc["running_partition"]  = OtaManager::runningPartitionLabel();
    doc["previous_partition"] = OtaManager::previousPartitionLabel();
    doc["pending_verify"]     = OtaManager::isPendingVerify();
    doc["rollback_capable"]   = OtaManager::isRollbackCapable();
    // Pass 5 5.6 — countdown until the rollback watchdog auto-confirms.
    // Zero when not pending or already confirmed; lets the UI surface a
    // "Confirming in N s" banner on the Update page.
    doc["confirm_in_ms"]      = OtaManager::millisUntilConfirm();
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/ota/confirm — confirm current firmware as stable
// ---------------------------------------------------------------------------
static void handleOtaConfirm(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF
    if (OtaManager::confirm()) {
        req->send(200, "application/json", "{\"ok\":true}");
    } else {
        req->send(500, "application/json", "{\"ok\":false,\"error\":\"confirm failed\"}");
    }
}

// ---------------------------------------------------------------------------
// POST /api/ota/rollback — revert to previous firmware partition and restart
// ---------------------------------------------------------------------------
static void handleOtaRollback(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF
    req->send(200, "application/json",
              "{\"ok\":true,\"message\":\"Rolling back and restarting...\"}");
    // Set a flag consumed by loop() — avoids delay(200) blocking the AsyncTCP
    // worker while waiting for the response to be transmitted.  (AUDIT 3.16)
    g_pendingOtaRollback.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Pass 5 phase 3: generic /api/modules* endpoints.
//
// Coexists with the legacy /save_* handlers — both paths write to the same
// DeviceConfig, so either one staying the authoritative source of truth is
// fine during the transition.  Legacy save_* are kept through §5.8 step 5.
// ---------------------------------------------------------------------------

// GET /api/modules → [{id,name,enabled,hasUI}, ...]
static void handleApiModulesIndex(AsyncWebServerRequest* req) {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    moduleRegistry.toIndexJson(arr);
    sendJsonResponse(req, doc);
}

// GET /api/modules/:id → {id,name,enabled,hasUI,config}
// The :id is extracted from the URL by the dispatcher below.
static void handleApiModuleDetail(AsyncWebServerRequest* req, const String& id) {
    JsonDocument doc;
    JsonObject obj = doc.to<JsonObject>();
    if (!moduleRegistry.toDetailJson(id.c_str(), obj)) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"unknown module\"}");
        return;
    }
    sendJsonResponse(req, doc);
}

// GET /api/modules/:id/schema → the form's {"fields":[…]}, sent as it is
// stored: gzipped, with Content-Encoding: gzip, the way the failsafe page is.
// The browser inflates it; the firmware never holds it uncompressed. Every
// browser that can run the settings page accepts gzip, so there is no plain
// fallback to keep in flash. 404 for a module without a form.
static void handleApiModuleSchema(AsyncWebServerRequest* req, const String& id) {
    IModule* mod = moduleRegistry.getById(id.c_str());
    const ModuleSchema s = mod ? mod->schema() : ModuleSchema{nullptr, 0};
    if (!s.gz) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"no form\"}");
        return;
    }
    AsyncWebServerResponse* resp = req->beginResponse_P(200, "application/json", s.gz, s.len);
    if (!resp) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    resp->addHeader("Content-Encoding", "gzip");
    req->send(resp);
}

// POST /api/modules/:id with JSON body → load() + persist.
// Uses an AsyncCallbackJsonWebHandler-style manual body buffer because the
// project already parses JSON bodies this way elsewhere.
static void handleApiModuleUpdate(AsyncWebServerRequest* req, const String& id,
                                   uint8_t* data, size_t len) {
    if (!requireMutatingAuth(req)) return;
    // TODO: JSON-body CSRF — CsrfToken::require() only reads form/query
    // params, so JSON callers must include ?csrf=... in the query string
    // until X-CSRF-Token header support lands.
    IModule* mod = moduleRegistry.getById(id.c_str());
    if (!mod) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"unknown module\"}");
        return;
    }
    JsonDocument body;
    DeserializationError err = deserializeJson(body, (const char*)data, len);
    if (err) {
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
        return;
    }
    JsonObjectConst cfg = body["config"].is<JsonObjectConst>()
                          ? body["config"].as<JsonObjectConst>()
                          : body.as<JsonObjectConst>();

    // ── A 400 HAS TO MEAN NOTHING HAPPENED ──────────────────────────────────
    //
    // It did not. IModule::load() is a merge, not a transaction: every
    // config-backed module writes fields into the live DeviceConfig as it
    // parses them and returns false only at the end, when it finds the bad
    // one. WiFiModule is the clearest case — mode, SSID and password are
    // already in `config` by the time a malformed static IP fails the
    // payload. This handler then answered "validation failed" and returned
    // without saving, so the device ran on a configuration the caller had
    // been told was rejected, and the next unrelated saveConfig() — a theme
    // change, /save_time, a module toggle — wrote it to flash.
    //
    // So the config is snapshotted and put back when load() refuses. On the
    // heap, because sizeof(DeviceConfig) is about a kilobyte and this runs on
    // the AsyncTCP worker's stack; nothrow, because failing to snapshot must
    // mean "do not attempt the load" rather than an abort.
    //
    // WHAT THIS DOES NOT COVER, and cannot from here: a module that keeps its
    // own members outside DeviceConfig (HeaterModule's pin and setpoints,
    // OtaModule's confirm policy, ForecastModule's location). Those still
    // apply field by field, and a module whose load() can reject a payload
    // ought to validate before it assigns. The snapshot is the floor, not the
    // contract — see the note on load() in src/core/IModule.h.
    DeviceConfig* snapshot = new (std::nothrow) DeviceConfig(config);
    if (!snapshot) {
        req->send(503, "application/json",
                  "{\"ok\":false,\"error\":\"out of memory — config not touched\"}");
        return;
    }

    if (!mod->load(cfg)) {
        config = *snapshot;            // put back what load() half-applied
        delete snapshot;
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"validation failed\"}");
        return;
    }
    delete snapshot;

    // AFTER the load, not before it. A rejected payload used to leave the
    // module enabled or disabled anyway — which for HeaterModule means an
    // output energised or dropped by a request that answered 400.
    if (body["enabled"].is<bool>()) mod->setEnabled(body["enabled"].as<bool>());
    // Persist: saveConfig() already shadows modules.json via moduleRegistry.
    saveConfig();
    req->send(200, "application/json", "{\"ok\":true}");
}

// POST /api/modules/:id/enable?on=1  — fast enable/disable without requiring
// the full config body.  Modules that cannot hot-restart still honour the
// flag; the next saveConfig() persists it and the caller can reboot via
// /restart if needed (audit Pass 5 5.3 "enable endpoint").
static void handleApiModuleEnable(AsyncWebServerRequest* req, const String& id) {
    if (!requireMutatingAuth(req)) return;   // was rate-limit only — add CSRF
    IModule* mod = moduleRegistry.getById(id.c_str());
    if (!mod) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"unknown module\"}");
        return;
    }
    bool on = true;
    const String* onArg = formArg(req, "on");
    if (!onArg) onArg = queryArg(req, "on");
    if (onArg) on = *onArg == "1";
    mod->setEnabled(on);

    // Try a hot (re)start first; modules that cannot hot-cycle return false
    // from start() and the caller gets restartRequired=true in the reply.
    bool restartRequired = false;
    if (on) {
        if (!mod->start()) restartRequired = true;
    } else {
        mod->stop();
    }
    saveConfig();

    JsonDocument outDoc;
    outDoc["ok"] = true;
    outDoc["enabled"] = on;
    outDoc["restartRequired"] = restartRequired;
    sendJsonResponse(req, outDoc);
}

// ---------------------------------------------------------------------------
// R20 — POST /api/modules/:id/restart
// Calls module.stop() then module.start() without changing the enabled flag.
// Modules whose start() returns false (e.g. WiFi: can't bring the radio
// down on the AsyncTCP worker) report restartRequired=true so the caller
// knows to POST /restart for a device reboot.
// ---------------------------------------------------------------------------
static void handleApiModuleRestart(AsyncWebServerRequest* req, const String& id) {
    if (!requireMutatingAuth(req)) return;
    IModule* mod = moduleRegistry.getById(id.c_str());
    if (!mod) {
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"unknown module\"}");
        return;
    }

    bool restartRequired = false;
    if (mod->isEnabled()) {
        mod->stop();
        if (!mod->start()) restartRequired = true;
    } else {
        // Disabled modules: still allow the call but report nothing happened.
        restartRequired = false;
    }

    JsonDocument outDoc;
    outDoc["ok"]              = true;
    outDoc["id"]              = mod->getId();
    outDoc["restartRequired"] = restartRequired;
    sendJsonResponse(req, outDoc);
}

// ---------------------------------------------------------------------------
// WiFi scan + credential-test endpoints (Pass 5 5.5 phase 1).
//
// Both endpoints are fully async-safe — no call inside an AsyncWebServer
// handler blocks the AsyncTCP task.  Strategy:
//   • scan: WiFi.scanNetworks(async=true) → GET polls via WiFi.scanComplete()
//   • test: a short-lived FreeRTOS task runs the connect-and-wait loop;
//           handlers only touch a file-static state machine (g_wtState).
// Both responses go through sendJsonResponse (JsonResponse.h): measured,
// then written in 512 B blocks, never one big contiguous buffer.
// ---------------------------------------------------------------------------

// ── WiFi test state machine ─────────────────────────────────────────────────
// g_wtState written from wifiTestTaskFn (separate FreeRTOS task, potentially
// on the other core) and read/consumed from AsyncTCP worker — requires
// release/acquire ordering so ip/rssi writes are visible to the reader before
// it observes WT_SUCCESS.  (AUDIT 3.11)
enum WifiTestState : uint8_t {
    WT_IDLE = 0, WT_RUNNING, WT_SUCCESS, WT_FAILED
};
static std::atomic<WifiTestState> g_wtState{WT_IDLE};
static char     g_wtSsid[33]        = "";
static char     g_wtPassword[65]    = "";
static int32_t  g_wtRssi            = 0;
static char     g_wtIp[20]          = "";
static char     g_wtError[48]       = "";

static void wifiTestTaskFn(void* /*arg*/) {
    // Save mode so a bad password can't drop a user who's connected over the
    // serving AP.  AP_STA keeps the AP alive during the probe.
    //
    // A Collector that is itself a client has to leave its network for the
    // probe: one radio, one association. WL_CONNECTED below would otherwise
    // still be the old link, so the page's request goes out first and the
    // link is dropped before the probe starts.
    WiFiMode_t priorMode = WiFi.getMode();
    if (wifiConnectedAsClient) {
        vTaskDelay(pdMS_TO_TICKS(300));     // let the 202 reach the browser
        WiFi.disconnect(/*wifioff=*/false, /*eraseap=*/false);
        vTaskDelay(pdMS_TO_TICKS(200));
    } else if (priorMode == WIFI_AP_STA) {
        // tickWifiFallback() was trying the configured network: end that, so
        // that WL_CONNECTED below can only mean the tested one.
        WiFi.disconnect(/*wifioff=*/false, /*eraseap=*/false);
        vTaskDelay(pdMS_TO_TICKS(200));
        priorMode = WIFI_AP;
    }
    WiFi.mode(WIFI_AP_STA);
    // The probe asks for an address; the configured fixed one belongs to the
    // other network. beginConfiguredWifi() sets it again.
    if (config.network.useStaticIP) WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
    WiFi.begin(g_wtSsid, g_wtPassword);

    constexpr uint32_t TIMEOUT_MS = 8000;
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED &&
           millis() - start < TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (WiFi.status() == WL_CONNECTED) {
        g_wtRssi = WiFi.RSSI();
        strlcpy(g_wtIp, WiFi.localIP().toString().c_str(), sizeof(g_wtIp));
        // release-store: ip/rssi writes above are visible to any thread that
        // observes WT_SUCCESS via an acquire-load.
        g_wtState.store(WT_SUCCESS, std::memory_order_release);
    } else {
        strlcpy(g_wtError, "timeout or auth failure", sizeof(g_wtError));
        g_wtState.store(WT_FAILED, std::memory_order_release);
    }

    // Tear down the probe connection but keep stored NVS creds intact —
    // `eraseap=true` would wipe the user's real saved network on a failed
    // test, which is decidedly not what they signed up for.
    WiFi.disconnect(/*wifioff=*/false, /*eraseap=*/false);
    WiFi.mode(priorMode);
    // Back to the configured network. Without this a Collector running as a
    // client stayed off it until a restart: the core reconnects by itself
    // only after a link it lost, not after one that was closed here.
    wifiReconnectConfigured();
    g_wifiTestRunning.store(false);
    vTaskDelete(nullptr);
}

// GET /api/modules/wifi/scan  — starts an async scan on first call, returns
// the cached results on subsequent calls.  Never blocks more than a handful
// of microseconds.  Response shape:
//   • scan in progress: {ok, scanning:true}
//   • results ready:    {ok, scanning:false, count, networks:[…]}
static void handleApiWifiScan(AsyncWebServerRequest* req) {
    if (rateLimit429(req)) return;

    int n = WiFi.scanComplete();
    JsonDocument doc;

    if (n == WIFI_SCAN_RUNNING) {
        doc["ok"] = true;
        doc["scanning"] = true;
    } else if (n == WIFI_SCAN_FAILED || n < 0) {
        // No scan pending → kick a fresh one off.  ESP32 transparently goes
        // AP_STA for the duration so the serving AP stays up.
        WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false);
        doc["ok"] = true;
        doc["scanning"] = true;
    } else {
        doc["ok"] = true;
        doc["scanning"] = false;
        doc["count"] = n;
        JsonArray arr = doc["networks"].to<JsonArray>();
        for (int i = 0; i < n && i < 32; i++) {    // cap at 32 entries
            JsonObject o = arr.add<JsonObject>();
            o["ssid"]    = WiFi.SSID(i);
            o["rssi"]    = WiFi.RSSI(i);
            o["channel"] = WiFi.channel(i);
            o["secure"]  = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
        }
        WiFi.scanDelete();   // free slots so the next GET triggers a new scan
    }

    sendJsonResponse(req, doc);
}

// POST /api/modules/wifi/test  — kicks off a credential probe in a worker
// task and returns immediately with 202.  Clients poll the same path with
// GET to retrieve the result.  Body: {"ssid":"...","password":"..."}.
static void handleApiWifiTest(AsyncWebServerRequest* req,
                              uint8_t* data, size_t len) {
    if (!requireMutatingAuth(req)) return;
    // TODO: JSON-body CSRF — CsrfToken::require() only reads form/query
    // params, so JSON callers must include ?csrf=... in the query string
    // until X-CSRF-Token header support lands.

    JsonDocument body;
    if (deserializeJson(body, (const char*)data, len)) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad json\"}");
        return;
    }
    const char* ssid = body["ssid"] | "";
    const char* pw   = body["password"] | "";
    if (!*ssid) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"missing ssid\"}");
        return;
    }
    if (g_wtState.load(std::memory_order_relaxed) == WT_RUNNING) {
        req->send(409, "application/json",
                  "{\"ok\":false,\"error\":\"test already running\"}");
        return;
    }

    // A blank password for the saved network means the saved one, as it does
    // when the page is saved.
    if (!*pw && strcmp(ssid, config.network.clientSSID) == 0)
        pw = config.network.clientPassword;

    // The network this Collector is on right now, same password: the answer
    // is known, and probing it would only drop the browser that asks.
    if (wifiConnectedAsClient && WiFi.status() == WL_CONNECTED &&
        strcmp(ssid, config.network.clientSSID) == 0 &&
        strcmp(pw, config.network.clientPassword) == 0) {
        g_wtRssi = WiFi.RSSI();
        strlcpy(g_wtIp, WiFi.localIP().toString().c_str(), sizeof(g_wtIp));
        g_wtState.store(WT_SUCCESS, std::memory_order_release);
        req->send(202, "application/json", "{\"ok\":true,\"state\":\"running\"}");
        return;
    }

    strlcpy(g_wtSsid,     ssid, sizeof(g_wtSsid));
    strlcpy(g_wtPassword, pw,   sizeof(g_wtPassword));
    g_wtRssi  = 0;
    g_wtIp[0] = '\0';
    g_wtError[0] = '\0';
    // Task creation provides the barrier that makes ssid/pw visible to the
    // newly spawned task; relaxed store is sufficient here.
    g_wtState.store(WT_RUNNING, std::memory_order_relaxed);
    g_wifiTestRunning.store(true);

    BaseType_t rc = xTaskCreate(wifiTestTaskFn, "wifiTest", 4096,
                                 nullptr, 1, nullptr);
    if (rc != pdPASS) {
        g_wtState.store(WT_IDLE, std::memory_order_relaxed);
        g_wifiTestRunning.store(false);
        req->send(500, "application/json",
                  "{\"ok\":false,\"error\":\"cannot spawn task\"}");
        return;
    }
    req->send(202, "application/json",
              "{\"ok\":true,\"state\":\"running\"}");
}

// GET /api/modules/wifi/test  — poll current test state.  Returns one of
// {state:"idle"}, {state:"running"}, {state:"success",rssi,ip},
// {state:"failed",error}.  Consumes the result on read so repeated polls
// after success/failed return "idle" (client gets one shot).
static void handleApiWifiTestPoll(AsyncWebServerRequest* req) {
    JsonDocument doc;
    doc["ok"] = true;
    // acquire-load: synchronises-with the release-store in wifiTestTaskFn so
    // g_wtRssi / g_wtIp / g_wtError are visible when SUCCESS/FAILED is seen.
    switch (g_wtState.load(std::memory_order_acquire)) {
        case WT_RUNNING:
            doc["state"] = "running";
            break;
        case WT_SUCCESS:
            doc["state"] = "success";
            doc["rssi"]  = g_wtRssi;
            doc["ip"]    = g_wtIp;
            g_wtState.store(WT_IDLE, std::memory_order_relaxed);  // consume
            break;
        case WT_FAILED:
            doc["state"] = "failed";
            doc["error"] = g_wtError;
            g_wtState.store(WT_IDLE, std::memory_order_relaxed);  // consume
            break;
        case WT_IDLE:
        default:
            doc["state"] = "idle";
            break;
    }
    sendJsonResponse(req, doc);
}

// Dispatcher — ESPAsyncWebServer's on() does exact-match only, so we register
// a single handler at "/api/modules/" that parses the tail segment.
static void handleApiModulesDispatch(AsyncWebServerRequest* req) {
    // GET /api/modules/:id  (update path handled by body callback below)
    String url = req->url();
    const char* prefix = "/api/modules/";
    if (!url.startsWith(prefix)) {
        req->send(404, "application/json", "{\"ok\":false}");
        return;
    }
    String id = url.substring(strlen(prefix));
    // Strip trailing slash or query if present.
    int q = id.indexOf('?'); if (q >= 0) id.remove(q);
    if (id.endsWith("/")) id.remove(id.length() - 1);
    if (id.length() == 0) {                 // /api/modules/ with no id
        req->send(400, "application/json", "{\"ok\":false,\"error\":\"missing id\"}");
        return;
    }
    if (req->method() == HTTP_GET) {
        // "/api/modules/<id>" also answers "/api/modules/<id>/…" (see the
        // route-ordering note in registerApiRoutes), which is how the schema
        // arrives here without a route of its own.
        if (id.endsWith("/schema")) {
            id.remove(id.length() - strlen("/schema"));
            handleApiModuleSchema(req, id);
            return;
        }
        handleApiModuleDetail(req, id);
        return;
    }
    // POST lands here only after the body callback has run; the body is
    // delivered via the onBody handler registered alongside this route.
    req->send(405, "application/json", "{\"ok\":false,\"error\":\"method not allowed\"}");
}

// ---------------------------------------------------------------------------
// GET /api/backup — full-state JSON snapshot (Pass 5 5.7).
//
// Bundles the JSON-layer config files into a single download so users can
// archive a complete known-good state and restore it on a new device:
//   /config/modules.json  → backup.modules
//   /config/sensors.json  → backup.sensors
//   platform_config.json  → backup.platform
// plus a header section identifying the device + firmware + boot count.
//
// /export_settings continues to expose the binary core config; clients
// that need the full picture fetch both and merge.  Restore is intentionally
// a separate endpoint (not yet shipped) — backup is the safe-to-ship slice.
// ---------------------------------------------------------------------------
static void handleApiBackup(AsyncWebServerRequest* req) {
    // Serialise against background config writes — handleApiData uses the
    // same configMutex pattern, and saveConfig() / handleApiModuleUpdate
    // can race with us otherwise.  500 ms is plenty for a JSON read pass.
    if (!configMutex || xSemaphoreTake(configMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        req->send(503, "application/json", "{\"ok\":false,\"error\":\"busy\"}");
        return;
    }

    // Suggest a sensible filename so curl -OJ / browser save-as gets it
    // right (e.g. "waterlogger-backup-c8df84c4ed68-42.json").
    String fname = "waterlogger-backup-";
    fname += config.deviceId[0] ? config.deviceId : "device";
    fname += "-";
    fname += String((unsigned)bootCount);
    fname += ".json";

    JsonDocument doc;
    doc["version"] = 1;
    // Prefer wall-clock time when the RTC has been set; fall back to uptime
    // seconds when it hasn't (gemini review PR #51).  Restore code can tell
    // the two apart by checking time_valid.
    if (rtcValid) {
        time_t now = 0; time(&now);
        doc["created_at"] = (uint32_t)now;
        doc["time_valid"] = true;
    } else {
        doc["created_at"] = (uint32_t)(millis() / 1000UL);
        doc["time_valid"] = false;
    }

    JsonObject dev = doc["device"].to<JsonObject>();
    dev["name"]       = config.deviceName[0] ? config.deviceName : "Water Logger";
    dev["id"]         = jsonCopy(config.deviceId);
    dev["firmware"]   = getVersionString();
    dev["boot_count"] = bootCount;

    // Deserialize each shadow file directly into the parent doc to avoid
    // the temp-doc + deep-copy round-trip (gemini review PR #51).
    auto inhaleJsonFile = [](JsonObject parent, const char* key, const char* path,
                             fs::FS* fs) {
        if (!fs || !fs->exists(path)) return;
        File f = fs->open(path, FILE_READ);
        if (!f) return;
        // 16 KB cap — same as ExportManager / SensorManager input caps;
        // beyond that we'd risk OOM on the AsyncTCP worker.
        if (f.size() > 16 * 1024) { f.close(); return; }
        JsonVariant slot = parent[key].to<JsonVariant>();
        if (deserializeJsonFile(slot, f) != DeserializationError::Ok) {
            parent.remove(key);
        }
        f.close();
    };

    // All three are settings, so on LittleFS whatever the storage
    // (configFs()). modules.json is only ever written there by saveConfig().
    fs::FS* modulesFs = littleFsAvailable ? static_cast<fs::FS*>(&LittleFS) : nullptr;

    // Each section is best-effort — a missing file just leaves the key off
    // the response.  Restore code (future) must cope with absent keys.
    // Acquire fsMutex around all three reads so StorageTask / saveConfig can't
    // write a file mid-read.  Lock ordering: configMutex (already held) →
    // fsMutex — consistent with saveConfig which takes only fsMutex.  (AUDIT 3.20)
    if (fsMutex && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        inhaleJsonFile(doc.as<JsonObject>(), "modules",  "/config/modules.json", modulesFs);
        inhaleJsonFile(doc.as<JsonObject>(), "sensors",  "/config/sensors.json", configFs());
        inhaleJsonFile(doc.as<JsonObject>(), "platform", "/platform_config.json", configFs());
        xSemaphoreGive(fsMutex);
    } else {
        // Best-effort on timeout — files may be mid-write but we still send
        // whatever was deserialized rather than returning 503.
        inhaleJsonFile(doc.as<JsonObject>(), "modules",  "/config/modules.json", modulesFs);
        inhaleJsonFile(doc.as<JsonObject>(), "sensors",  "/config/sensors.json", configFs());
        inhaleJsonFile(doc.as<JsonObject>(), "platform", "/platform_config.json", configFs());
    }

    xSemaphoreGive(configMutex);
    sendJsonResponse(req, doc, 200, fname.c_str());
}

// ---------------------------------------------------------------------------
// GET /api/alerts — returns current rules + in-RAM history as JSON
// ---------------------------------------------------------------------------
static void handleApiAlertsGet(AsyncWebServerRequest* req) {
    JsonDocument doc;
    alertEngine.toJson(doc, (uint32_t)time(nullptr));
    sendJsonResponse(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/alerts — replace the whole rules document and persist it
// ---------------------------------------------------------------------------
// The JSON bodies this file takes. Eight alert rules with long names are about
// 2 KB, more than one TCP segment, so all of them go through accumulateBody().
static constexpr size_t API_MAX_BODY = 4096;
// Eight rules of three conditions each.
static constexpr size_t ALERTS_MAX_BODY = 6144;
static void handleApiAlertsSave(AsyncWebServerRequest* req,
                                uint8_t* data, size_t len) {
    if (!requireMutatingAuth(req)) return;
    // TODO: JSON-body CSRF — CsrfToken::require() only reads form/query
    // params, so JSON callers must include ?csrf=... in the query string
    // until X-CSRF-Token header support lands.
    if (!alertEngine.fromJson(data, len)) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid JSON or save failed\"}");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// POST /api/alerts/snooze — body: {"rule_id":"...","until_ts":1234567890}
// ---------------------------------------------------------------------------
static void handleApiAlertsSnooze(AsyncWebServerRequest* req,
                                  uint8_t* data, size_t len) {
    if (!requireMutatingAuth(req)) return;
    // TODO: JSON-body CSRF — CsrfToken::require() only reads form/query
    // params, so JSON callers must include ?csrf=... in the query string
    // until X-CSRF-Token header support lands.
    JsonDocument doc;
    if (deserializeJson(doc, (const char*)data, len) != DeserializationError::Ok) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid JSON\"}");
        return;
    }
    const char* ruleId  = doc["rule_id"]  | "";
    uint32_t    until   = doc["until_ts"] | (uint32_t)0;

    if (!ruleId[0]) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"rule_id required\"}");
        return;
    }
    if (!alertEngine.snooze(ruleId, until)) {
        req->send(404, "application/json",
                  "{\"ok\":false,\"error\":\"rule not found\"}");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// GET /api/alerts/toasts — drain the pending toast notification queue
// ---------------------------------------------------------------------------
static void handleApiAlertsToasts(AsyncWebServerRequest* req) {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    AlertToast toast;
    while (alertEngine.popToast(toast)) {
        JsonObject o = arr.add<JsonObject>();
        o["rule_id"] = jsonCopy(toast.rule_id);
        o["name"]    = jsonCopy(toast.name);
        alertValuesToJson(o, toast.values);
        o["ts"]      = toast.ts;
    }
    // The toasts are taken off the queue: a busy answer would lose them.
    sendJsonAnswer(req, doc);
}

// ---------------------------------------------------------------------------
// POST /api/i2c_scan[?bus=N] — scan an I2C bus and return detected addresses
//
// `bus` defaults to 0. Only buses a sensor has already brought up can be
// scanned: the pins are a property of the sensor config, so there is nothing
// to scan on a bus nobody has claimed. Scanning an unconfigured bus would mean
// guessing pins and calling begin() behind the sensor task's back.
//
// The response stays a bare array of address strings for backwards
// compatibility with the existing UI.
// ---------------------------------------------------------------------------
static void handleApiI2cScan(AsyncWebServerRequest* req) {
    if (!requireMutatingAuth(req)) return;   // rate-limit + CSRF

    uint8_t bus = 0;
    const String* busArg = formArg(req, "bus");
    if (!busArg) busArg = queryArg(req, "bus");
    if (busArg) bus = (uint8_t)busArg->toInt();

    // Safe to check without the lock: the controller count is a compile-time
    // property of the chip and never changes.
    if (bus >= I2CBus::hardwareBusCount()) {
        req->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bus not available on this chip\"}");
        return;
    }

    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();

    // Acquire the I2C bus mutex if available (same guard used by sensors).
    // One mutex covers every bus — see I2CBus.h on why that is deliberate.
    extern SemaphoreHandle_t wireMutex;
    bool tookMutex = false;
    if (wireMutex) {
        tookMutex = (xSemaphoreTake(wireMutex, pdMS_TO_TICKS(500)) == pdTRUE);
    }
    if (!tookMutex) {
        req->send(503, "application/json",
                  "{\"ok\":false,\"error\":\"bus busy\"}");
        return;
    }

    // Resolve the handle only AFTER the lock. A config reload takes wireMutex
    // and calls I2CBus::resetAll(), which end()s the peripheral and frees the
    // driver's rx/tx buffers — so a pointer fetched before blocking on the
    // mutex could name a bus that was torn down while we waited.
    TwoWire* wire = I2CBus::get(bus);
    if (!wire) {
        xSemaphoreGive(wireMutex);
        req->send(409, "application/json",
                  "{\"ok\":false,\"error\":\"bus not configured — assign an I2C sensor to it first\"}");
        return;
    }

    for (uint8_t addr = 0x01; addr <= 0x7F; addr++) {
        wire->beginTransmission(addr);
        if (wire->endTransmission() == 0) {
            char hex[7];
            snprintf(hex, sizeof(hex), "0x%02X", addr);
            arr.add(hex);
        }
    }
    xSemaphoreGive(wireMutex);

    sendJsonResponse(req, doc);
}


// ---------------------------------------------------------------------------
void registerApiRoutes(AsyncWebServer& server) {
#ifdef FEATURE_REMOTE_NODES
    registerIngestHandler(server);
#endif
    server.on("/api/data",              HTTP_GET,  handleApiData);
    server.on("/api/sparks",            HTTP_GET,  handleApiSparks);
    server.on("/api/latest",            HTTP_GET,  handleApiLatest);
    // Longer path first: "/api/sensors" also matches "/api/sensors/…".
    server.on("/api/sensors/read_now",  HTTP_GET,  handleApiSensorReadNow);
    server.on("/api/sensors",           HTTP_GET,  handleApiSensors);
    server.on("/api/diag",              HTTP_GET,  handleApiDiag);
    server.on("/api/log",               HTTP_GET,  handleApiLog);
    server.on("/api/backup",            HTTP_GET,  handleApiBackup);
#ifdef FEATURE_ESPNOW_INGEST
    server.on("/api/espnow/status",     HTTP_GET,  handleEspnowStatus);
    server.on("/api/espnow/pair",       HTTP_POST, handleEspnowPair);
    server.on("/api/espnow/node",       HTTP_POST, handleEspnowNode);
    server.on("/api/espnow/add",        HTTP_POST, handleEspnowAdd);
    server.on("/api/espnow/config",     HTTP_POST, handleEspnowConfig);
    server.on("/api/espnow/forget",     HTTP_POST, handleEspnowForget);
#endif
#ifdef FEATURE_REMOTE_NODES
    server.on("/api/remote/status",     HTTP_GET,  handleApiRemoteStatus);
    // Node configuration and the network handover, docs/NODE_CONFIG.md §7.
    // JSON bodies, accumulated across segments by NodeCfgApi.cpp.
    nodeCfgBegin();
    server.on("/api/nodes/config",      HTTP_GET,  handleNodesConfigGet);
    server.on("/api/nodes/config",      HTTP_POST, answeredInBody, nullptr,
              handleNodesConfigBody);
    server.on("/api/nodes/handover",    HTTP_GET,  handleNodesHandoverGet);
    server.on("/api/nodes/handover",    HTTP_POST, answeredInBody, nullptr,
              handleNodesHandoverBody);
    // Node firmware updates, docs/NODE_OTA.md §2.3. The store reads the SD
    // card, mounted by initStorage() long before this runs. /bin is for the
    // nodes and checks their ingest token itself. The two longer paths are
    // registered FIRST: a plain path also matches "<path>/…" in this
    // library, so /api/nodes/fw would otherwise take the upload and /bin.
    nodeFwBegin();
    server.on("/api/nodes/fw/upload",   HTTP_POST, handleNodesFwUploadDone,
              handleNodesFwUpload);
    server.on("/api/nodes/fw/bin",      HTTP_GET,  handleNodesFwBin);
    server.on("/api/nodes/fw",          HTTP_GET,  handleNodesFwGet);
    server.on("/api/nodes/fw",          HTTP_POST, answeredInBody, nullptr,
              handleNodesFwBody);
#endif
#ifdef FEATURE_KINDLE_DASHBOARD
    // Kindle dashboard updates, docs/KINDLE_UPDATE.md §2. The upload FIRST,
    // for the same reason as /api/nodes/fw/upload: a plain path also matches
    // "<path>/…" in this library.
    kindlePkgBegin();
    server.on("/api/kindle/pkg/upload", HTTP_POST, handleKindlePkgUploadDone,
              handleKindlePkgUpload);
    server.on("/api/kindle/pkg",        HTTP_GET,  handleKindlePkgGet);
    server.on("/api/kindle/pkg",        HTTP_POST, handleKindlePkgPost);
    server.on("/api/kindle/config",     HTTP_GET,  handleKindleConfigGet);
    server.on("/api/kindle/config",     HTTP_POST, handleKindleConfigPost);
    server.on("/api/kindle/slots",      HTTP_GET,  handleKindleSlotsGet);
    // A JSON body rather than form fields, so the whole layout arrives as one
    // document — and it is ACCUMULATED, not required to arrive in one packet.
    //
    // The one-shot guard the wifi test uses was copied here, and it was wrong
    // the moment the editor grew past a single segment: eleven places round-trip
    // at about 1.2 KB with nothing typed into them and over 2 KB once captions
    // are, so AsyncTCP splits the body at the window size and every save of a
    // filled-in layout came back 413. The wifi test's body is a handful of
    // bytes and never splits, which is why the pattern looked safe.
    //
    // Bounded at KINDLE_SLOTS_MAX_BYTES, the same cap the stored file has, so
    // the two cannot disagree about what is too big.
    server.on("/api/kindle/slots", HTTP_POST,
        [](AsyncWebServerRequest* r) { /* handled in the body callback */ },
        nullptr,
        [](AsyncWebServerRequest* r, uint8_t* data, size_t len,
           size_t index, size_t total) {
            if (total > KINDLE_SLOTS_MAX_BYTES) {
                r->send(413, "application/json",
                        "{\"ok\":false,\"error\":\"body too large\"}");
                return;
            }
            if (index == 0) {
                r->_tempObject = new (std::nothrow) String();
                if (!r->_tempObject) {
                    r->send(500, "application/json",
                            "{\"ok\":false,\"error\":\"out_of_memory\"}");
                    return;
                }
                // Registered immediately after the allocation: a client that
                // disconnects before the last chunk would otherwise orphan the
                // buffer, since the delete below never runs. delete on a null
                // pointer is well-defined, so this is safe after it too.
                r->onDisconnect([r]() {
                    delete static_cast<String*>(r->_tempObject);
                    r->_tempObject = nullptr;
                });
                static_cast<String*>(r->_tempObject)->reserve(total);
            }
            String* buf = static_cast<String*>(r->_tempObject);
            if (!buf) return;                       // an earlier chunk failed
            buf->concat(reinterpret_cast<const char*>(data), len);
            if (index + len >= total) {
                handleKindleSlotsPost(r, (uint8_t*)buf->c_str(), buf->length());
                delete buf;
                r->_tempObject = nullptr;
            }
        });
#endif
    server.on("/api/mqtt/ha_discovery", HTTP_POST, handleMqttHaDiscovery);
    server.on("/api/ota/status",        HTTP_GET,  handleOtaStatus);
    server.on("/api/ota/confirm",       HTTP_POST, handleOtaConfirm);
    server.on("/api/ota/rollback",      HTTP_POST, handleOtaRollback);

    // Pass 5 5.5 phase 1 — WiFi-specific helpers. Registered BEFORE the generic
    // per-module routes below: the fork prefix-matches, so the per-module GET
    // "/api/modules/wifi" would otherwise swallow "/api/modules/wifi/scan" and
    // "/api/modules/wifi/test". Only registered when the wifi module is present
    // so stripped-down builds don't pay the flash cost.
    if (moduleRegistry.getById("wifi")) {
        server.on("/api/modules/wifi/scan", HTTP_GET,  handleApiWifiScan);
        server.on("/api/modules/wifi/test", HTTP_GET,  handleApiWifiTestPoll);
        server.on("/api/modules/wifi/test", HTTP_POST, answeredInBody, nullptr,
            [](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
                String* buf = accumulateBody(r, data, len, index, total, API_MAX_BODY);
                if (!buf) return;
                handleApiWifiTest(r, (uint8_t*)buf->c_str(), buf->length());
                delete buf;
            });
    }

    // Pass 5 phase 3: generic module CRUD.
    //
    // IMPORTANT — route ordering vs. prefix matching:
    // ESPAsyncWebServer PREFIX-matches handlers, NOT exact-match as an earlier
    // comment here assumed. Handlers are tried in registration order and the
    // first whose canHandle() passes wins, so MORE-SPECIFIC paths MUST be
    // registered BEFORE shorter ones.
    //
    // This survived the move to ESP32Async/ESPAsyncWebServer unchanged, which
    // is worth stating because that version looks like it might have changed
    // it: a plain string route now builds an AsyncURIMatcher, and that class
    // does offer exact(), prefix() and dir() types. A bare `server.on("/x")`
    // selects its BackwardCompatible type, whose match is
    // `uri == url || url.startsWith(uri + "/")` — the same rule as before.
    // (A route string ending in `*` would now select the prefix type instead.
    // None of ours does; the list below is the reason not to add one casually.)
    //   • "/api/modules" registered first would swallow "/api/modules/<id>" —
    //     the detail/form GET would return the whole index array, so the UI
    //     shows "no configurable form".
    //   • "/api/modules/<id>" registered before "<id>/enable" / "<id>/restart"
    //     would swallow those POSTs.
    // Hence: per-module enable/restart first, then "/api/modules/<id>", and the
    // "/api/modules" index LAST.
    for (int i = 0; i < moduleRegistry.count(); i++) {
        String base = String("/api/modules/") + moduleRegistry.get(i)->getId();

        // POST /api/modules/:id/enable — flip a module without the full config
        // blob. Registered first so it isn't shadowed by /api/modules/:id POST.
        String enablePath = base + "/enable";
        server.on(enablePath.c_str(), HTTP_POST, [](AsyncWebServerRequest* r) {
            String url = r->url();
            String id = url.substring(strlen("/api/modules/"));
            // Strip query string before the suffix check — a URL like
            // /api/modules/wifi/enable?on=1 would otherwise leave the query in
            // `id` and break the endsWith.
            int q = id.indexOf('?');
            if (q >= 0) id.remove(q);
            if (id.endsWith("/enable")) id.remove(id.length() - strlen("/enable"));
            handleApiModuleEnable(r, id);
        });

        // R20 — POST /api/modules/:id/restart — stop() + start() without
        // changing the enabled flag. restartRequired=true means start() can't
        // hot-restart from a web handler (e.g. WiFi) — caller POSTs /restart.
        String restartPath = base + "/restart";
        server.on(restartPath.c_str(), HTTP_POST, [](AsyncWebServerRequest* r) {
            String url = r->url();
            String id = url.substring(strlen("/api/modules/"));
            int q = id.indexOf('?');
            if (q >= 0) id.remove(q);
            if (id.endsWith("/restart")) id.remove(id.length() - strlen("/restart"));
            handleApiModuleRestart(r, id);
        });

        // GET /api/modules/:id — detail object; GET /api/modules/:id/schema —
        // the gzipped form schema (both through the dispatcher)
        server.on(base.c_str(), HTTP_GET, handleApiModulesDispatch);

        // POST /api/modules/:id — save {enabled, config}. Body buffered via
        // onBody. Registered AFTER enable/restart so it doesn't prefix-swallow
        // them. ESPAsyncWebServer copies the URL internally, so stack-local
        // Strings are fine here.
        server.on(base.c_str(), HTTP_POST, answeredInBody, nullptr,
            [](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
                String* buf = accumulateBody(r, data, len, index, total, API_MAX_BODY);
                if (!buf) return;
                String url = r->url();
                String id  = url.substring(sizeof("/api/modules/") - 1);
                int q = id.indexOf('?'); if (q >= 0) id.remove(q);
                handleApiModuleUpdate(r, id, (uint8_t*)buf->c_str(), buf->length());
                delete buf;
            });
    }

    // Index LAST — the per-module GET routes above must be tried first so
    // "/api/modules/<id>" resolves to the detail handler, not this index.
    server.on("/api/modules", HTTP_GET, handleApiModulesIndex);

    // Alert engine endpoints (4.2 — new IoT features)
    // The longer paths go first, as above: "/api/alerts" also matches
    // "/api/alerts/…", so it would answer the toasts with the rules and take a
    // snooze for a new rule list. tools/check_route_order.py holds this.
    server.on("/api/alerts/toasts", HTTP_GET,  handleApiAlertsToasts);
    server.on("/api/alerts",        HTTP_GET,  handleApiAlertsGet);
    server.on("/api/i2c_scan",      HTTP_POST, handleApiI2cScan);

    // POST /api/alerts — whole-document replace; POST /api/alerts/snooze.
    // Accumulated: eight rules are more than one TCP segment, and taking only
    // a body that came in one piece meant the last ones could not be saved.
    server.on("/api/alerts/snooze", HTTP_POST, answeredInBody, nullptr,
        [](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
            String* buf = accumulateBody(r, data, len, index, total, API_MAX_BODY);
            if (!buf) return;
            handleApiAlertsSnooze(r, (uint8_t*)buf->c_str(), buf->length());
            delete buf;
        });
    server.on("/api/alerts", HTTP_POST, answeredInBody, nullptr,
        [](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
            String* buf = accumulateBody(r, data, len, index, total, ALERTS_MAX_BODY);
            if (!buf) return;
            handleApiAlertsSave(r, (uint8_t*)buf->c_str(), buf->length());
            delete buf;
        });
}
