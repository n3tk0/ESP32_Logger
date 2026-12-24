#include "AlertEngine.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
// Config.h pulls in setup.h, and this file needs it for a reason that is not
// obvious: the EXPORT_MQTT_ENABLED guard below. Nothing else in this
// translation unit's include chain reaches setup.h — AlertEngine.h,
// DataPipeline.h and MqttExporter.h all bottom out at SensorTypes.h and
// <Arduino.h> — so the macro was simply undefined here, and the block that
// publishes alerts over MQTT was compiled out of every default build. It
// looked enabled everywhere it was configured and never sent anything.
//
// Found when the deploy tools started passing the feature set on the command
// line: defining it for every TU brought 240 bytes of code back, which is
// what that missing block weighs.
#include "../core/Config.h"
#include "../utils/MutexGuard.h"
#include "../utils/AtomicWrite.h"
#include "../pipeline/DataPipeline.h"   // global fsMutex — serialise FS writes
#include <LittleFS.h>
#include "../export/MqttExporter.h"
#include "../utils/JsonIO.h"
#include "../utils/JsonCopy.h"   // jsonCopy

// Forward-declared in Logger.ino (same sketch scope as ApiHandlers.cpp)
#ifdef EXPORT_MQTT_ENABLED
extern MqttExporter* g_mqttExporter;
#endif

AlertEngine alertEngine;

// ---------------------------------------------------------------------------
// NOTE: global C++ constructors run via __libc_init_array() BEFORE
// app_main() / the FreeRTOS scheduler starts on ESP32-C3.  Any
// xSemaphoreCreate*() call at that point returns NULL because the heap
// allocator is not yet ready.  We therefore defer mutex creation to
// begin(), which is always called from application code after the
// scheduler is running.
AlertEngine::AlertEngine() {
    _mutex = nullptr;   // created in begin()
}

// ---------------------------------------------------------------------------
bool AlertEngine::begin(fs::FS& fs, const char* path) {
    // Create the mutex on first call (safe: scheduler is running by now).
    if (!_mutex) {
        _mutex = xSemaphoreCreateMutex();
        if (!_mutex) {
            // CRITICAL: without a mutex every AlertEngine operation is a no-op.
            // This is only possible if the FreeRTOS heap is exhausted — extremely
            // unlikely in normal operation, but the condition is visible via
            // GET /api/alerts → { "error": "mutex_init_failed" } and here.
            Log.println("[AlertEngine] CRITICAL: mutex create FAILED — alert system disabled");
            return false;
        }
    }

    _fs = &fs;
    strncpy(_path, path, sizeof(_path) - 1);
    _path[sizeof(_path) - 1] = '\0';

    File f = fs.open(path, FILE_READ);
    if (!f) {
        Log.printf("[AlertEngine] %s not found — starting empty\n", path);
        return true;   // not an error; first run
    }

    if (f.size() > 8 * 1024) {
        Log.printf("[AlertEngine] %s too large\n", path);
        f.close();
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJsonFile(doc, f);
    f.close();

    if (err) {
        Log.printf("[AlertEngine] JSON parse error: %s\n", err.c_str());
        return false;
    }

    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;

    // Load rules
    _ruleCount = 0;
    JsonArray rules = doc["rules"].as<JsonArray>();
    for (JsonObject o : rules) {
        if (_ruleCount >= ALERT_MAX_RULES) break;
        if (_parseRule(o, _rules[_ruleCount])) {
            _ruleCount++;
        }
    }

    // Restore persisted history ring so alert history survives reboots
    _histHead  = 0;
    _histCount = 0;
    JsonArray hist = doc["history"].as<JsonArray>();
    for (JsonObject ho : hist) {
        if (_histCount >= ALERT_HISTORY_MAX) break;
        HistEntry& e = _history[_histHead];
        e.ts    = ho["ts"]    | (uint32_t)0;
        e.value = ho["value"] | 0.0f;
        e.changed = ho["changed"] | false;
        strncpy(e.rule_id, ho["rule_id"] | "", sizeof(e.rule_id) - 1);
        e.rule_id[sizeof(e.rule_id) - 1] = '\0';
        _histHead = (_histHead + 1) % ALERT_HISTORY_MAX;
        _histCount++;
    }

    xSemaphoreGive(_mutex);
    Log.printf("[AlertEngine] loaded %d rule(s), %d history entries from %s\n",
                  _ruleCount, _histCount, path);
    return true;
}

// ---------------------------------------------------------------------------
bool AlertEngine::_parseRule(JsonObject o, Rule& r) const {
    const char* id = o["id"] | "";
    if (!id[0]) return false;

    strncpy(r.id,     id,               sizeof(r.id)     - 1); r.id    [sizeof(r.id)    - 1] = '\0';
    strncpy(r.name,   o["name"] | id,   sizeof(r.name)   - 1); r.name  [sizeof(r.name)  - 1] = '\0';
    r.enabled      = o["enabled"] | false;
    r.snooze_until = o["snooze_until"] | (uint32_t)0;

    JsonObjectConst expr = o["expr"];
    strncpy(r.sensor, expr["sensor"] | "",  sizeof(r.sensor) - 1); r.sensor[sizeof(r.sensor) - 1] = '\0';
    strncpy(r.metric, expr["metric"] | "",  sizeof(r.metric) - 1); r.metric[sizeof(r.metric) - 1] = '\0';
    strncpy(r.op,     expr["op"]     | ">", sizeof(r.op)     - 1); r.op    [sizeof(r.op)     - 1] = '\0';
    r.threshold  = expr["value"]      | 0.0f;
    r.duration_s = expr["duration_s"] | (uint32_t)0;

    // Reset runtime state when loading
    r.condFirstMetTs = 0;
    r.firing         = false;
    r.lastFiredTs    = 0;

    r.actions = _parseActions(o["actions"].as<JsonArrayConst>());
    if (r.actions == 0) r.actions = ACTION_TOAST;  // default

    return true;
}

// ---------------------------------------------------------------------------
uint8_t AlertEngine::_parseActions(JsonArrayConst arr) const {
    uint8_t mask = 0;
    for (JsonVariantConst v : arr) {
        const char* s = v.as<const char*>();
        if (!s) continue;
        if (strcmp(s, "toast")   == 0) mask |= ACTION_TOAST;
        if (strcmp(s, "mqtt")    == 0) mask |= ACTION_MQTT;
    }
    return mask;
}

// ---------------------------------------------------------------------------
void AlertEngine::evaluate(const SensorReading& r, uint32_t nowTs) {
    if (!_mutex) return;

    // R14 / AUDIT 15.8: stage MQTT-bound alerts inside the locked block
    // (via _dispatch → _pendingMqtt[]), then drain them WITHOUT _mutex
    // held so the MQTT publish (TLS network I/O, seconds) can never
    // block another evaluate() or risk deadlock against the exporter.
    SensorReading stagedMqtt[PENDING_MQTT_MAX];
    int           stagedCount = 0;
    {
        MutexGuard g(_mutex, pdMS_TO_TICKS(5));
        if (!g.isLocked()) return;

        _pendingMqtt      = stagedMqtt;   // _dispatch stages straight into it
        _pendingMqttCount = 0;

        for (int i = 0; i < _ruleCount; i++) {
            Rule& rule = _rules[i];
            if (!rule.enabled) continue;
            if (rule.snooze_until && nowTs < rule.snooze_until) continue;

            // Does this reading match the rule's sensor + metric?
            if (strcmp(r.sensorId, rule.sensor) != 0) continue;
            if (strcmp(r.metric,   rule.metric) != 0) continue;

            bool cond = _evalOp(r.value, rule.op, rule.threshold);

            if (cond) {
                if (rule.condFirstMetTs == 0) rule.condFirstMetTs = nowTs;

                bool durationMet = (rule.duration_s == 0) ||
                                   ((nowTs - rule.condFirstMetTs) >= rule.duration_s);

                if (!rule.firing && durationMet) {
                    rule.firing      = true;
                    rule.lastFiredTs = nowTs;
                    _dispatch(rule, r.value, nowTs);
                }
            } else {
                // Condition cleared — reset state
                rule.condFirstMetTs = 0;
                rule.firing         = false;
            }
        }

        stagedCount = _pendingMqttCount;
        if (stagedCount > PENDING_MQTT_MAX) stagedCount = PENDING_MQTT_MAX;
        _pendingMqtt      = nullptr;    // the array goes out of scope with this call
        _pendingMqttCount = 0;
    } // _mutex released

#ifdef EXPORT_MQTT_ENABLED
    // Handed to ExportTask, which owns the MQTT connection.
    for (int i = 0; g_mqttExporter && i < stagedCount; i++)
        if (!g_mqttExporter->queueAlert(stagedMqtt[i]))
            Log.println("[AlertEngine] MQTT alert not queued");
#endif
}

// ---------------------------------------------------------------------------
bool AlertEngine::firingRule(const char* sensor, const char* metric, uint32_t nowTs,
                             char* op, float& threshold) const {
    if (!_mutex) return false;
    MutexGuard g(_mutex, pdMS_TO_TICKS(100));
    if (!g.isLocked()) return false;
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& r = _rules[i];
        if (!r.enabled || !r.firing || nowTs < r.snooze_until) continue;
        if (strcmp(r.sensor, sensor) != 0 || strcmp(r.metric, metric) != 0) continue;
        memcpy(op, r.op, sizeof(r.op));
        threshold = r.threshold;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
bool AlertEngine::_evalOp(float val, const char* op, float threshold) const {
    if (strcmp(op, ">")  == 0) return val >  threshold;
    if (strcmp(op, "<")  == 0) return val <  threshold;
    if (strcmp(op, ">=") == 0) return val >= threshold;
    if (strcmp(op, "<=") == 0) return val <= threshold;
    if (strcmp(op, "==") == 0) return fabsf(val - threshold) < ALERT_FLOAT_EPS;
    return false;
}

// ---------------------------------------------------------------------------
void AlertEngine::_dispatch(const Rule& rule, float val, uint32_t ts) {
    // NOTE: called with _mutex held — keep quick, no blocking I/O
    _appendHistory(rule, val, ts);

    if (rule.actions & ACTION_TOAST) {
        _pushToast(rule, val, ts);
    }

#ifdef EXPORT_MQTT_ENABLED
    if ((rule.actions & ACTION_MQTT) && g_mqttExporter) {
        // R14 / AUDIT 15.8: stage the SensorReading into _pendingMqtt[]
        // INSTEAD of calling g_mqttExporter->send() directly. The send is
        // performed by the evaluate() caller after _mutex is released
        // (seconds-long TLS network I/O while holding the alert mutex
        // blocks every other evaluate() and risks deadlock if the
        // exporter ever takes its own lock).
        if (_pendingMqtt && _pendingMqttCount < PENDING_MQTT_MAX) {
            SensorReading& ar = _pendingMqtt[_pendingMqttCount++];
            memset(&ar, 0, sizeof(ar));
            strncpy(ar.sensorId,   rule.id,   sizeof(ar.sensorId)   - 1);
            strncpy(ar.sensorType, "alert",   sizeof(ar.sensorType) - 1);
            strncpy(ar.metric,     "fired",   sizeof(ar.metric)     - 1);
            ar.unit[0]   = '\0';
            ar.value     = val;
            ar.timestamp = ts;
            ar.quality   = QUALITY_GOOD;
        }
    }
#endif
}

// ---------------------------------------------------------------------------
void AlertEngine::_pushToast(const Rule& rule, float val, uint32_t ts) {
    AlertToast& t = _toasts[_toastHead];
    strncpy(t.rule_id, rule.id,   sizeof(t.rule_id) - 1);
    strncpy(t.name,    rule.name, sizeof(t.name)    - 1);
    t.value = val;
    t.ts    = ts;
    _toastHead = (_toastHead + 1) % ALERT_TOAST_MAX;
    // If ring is full, tail advances too (oldest toast dropped)
    if (_toastHead == _toastTail) {
        _toastTail = (_toastTail + 1) % ALERT_TOAST_MAX;
    }
}

// ---------------------------------------------------------------------------
// WHEN THIS REACHES FLASH: not here. _save() is called from fromJson() and
// snooze() — both web requests — so a fired alert's history entry survives a
// reboot only if a rule edit or a snooze happens to follow it. begin() does
// restore whatever the last save captured. Writing on every fire would put a
// flash write and fsMutex in ProcessingTask's path, which is why it does not
// happen; the gap is deliberate, but it was not written down anywhere.
void AlertEngine::_appendHistory(const Rule& rule, float val, uint32_t ts) {
    HistEntry& e = _history[_histHead];
    e.ts    = ts;
    e.value = val;
    e.changed = false;
    strncpy(e.rule_id, rule.id, sizeof(e.rule_id) - 1);
    _histHead = (_histHead + 1) % ALERT_HISTORY_MAX;
    if (_histCount < ALERT_HISTORY_MAX) _histCount++;
}

// ---------------------------------------------------------------------------
bool AlertEngine::popToast(AlertToast& out) {
    if (!_mutex) return false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return false;
    bool got = (_toastHead != _toastTail);
    if (got) {
        out = _toasts[_toastTail];
        _toastTail = (_toastTail + 1) % ALERT_TOAST_MAX;
    }
    xSemaphoreGive(_mutex);
    return got;
}

// ---------------------------------------------------------------------------
bool AlertEngine::hasToasts() const {
    return _toastHead != _toastTail;
}

// ---------------------------------------------------------------------------
void AlertEngine::toJson(JsonDocument& doc) const {
    if (!_mutex) {
        // Surface the failure so the UI can show a meaningful error instead of
        // silently rendering an empty alerts panel.
        doc["ok"]    = false;
        doc["error"] = "mutex_init_failed";
        doc["rules"].to<JsonArray>();
        doc["history"].to<JsonArray>();
        return;
    }
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        // Say WHY the panel is empty. A bare return left the caller with a
        // document carrying neither rules nor an error, which renders exactly
        // like a device with no rules configured — the one reading a user
        // cannot distinguish from the truth.
        doc["ok"]    = false;
        doc["error"] = "busy";
        doc["rules"].to<JsonArray>();
        doc["history"].to<JsonArray>();
        return;
    }

    JsonArray rArr = doc["rules"].to<JsonArray>();
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& rule = _rules[i];
        JsonObject o = rArr.add<JsonObject>();
        o["id"]          = jsonCopy(rule.id);
        o["name"]        = jsonCopy(rule.name);
        o["enabled"]     = rule.enabled;
        o["snooze_until"] = rule.snooze_until;
        o["firing"]      = rule.firing;
        o["last_fired"]  = rule.lastFiredTs;

        JsonObject expr = o["expr"].to<JsonObject>();
        expr["sensor"]     = jsonCopy(rule.sensor);
        expr["metric"]     = jsonCopy(rule.metric);
        expr["op"]         = jsonCopy(rule.op);
        expr["value"]      = rule.threshold;
        expr["duration_s"] = rule.duration_s;

        JsonArray acts = o["actions"].to<JsonArray>();
        if (rule.actions & ACTION_TOAST) acts.add("toast");
        if (rule.actions & ACTION_MQTT)  acts.add("mqtt");
    }

    // History — oldest-first
    JsonArray hArr = doc["history"].to<JsonArray>();
    int start = (_histCount < ALERT_HISTORY_MAX)
                ? 0
                : _histHead;   // oldest slot when ring is full
    for (int n = 0; n < _histCount; n++) {
        int idx = (start + n) % ALERT_HISTORY_MAX;
        const HistEntry& e = _history[idx];
        JsonObject ho = hArr.add<JsonObject>();
        ho["ts"]      = e.ts;
        ho["rule_id"] = jsonCopy(e.rule_id);
        ho["value"]   = e.value;
        ho["outcome"] = "fired";
        if (e.changed) ho["changed"] = true;
    }

    xSemaphoreGive(_mutex);
}

// ---------------------------------------------------------------------------
bool AlertEngine::fromJson(const uint8_t* body, size_t len) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc,
                                               (const char*)body, len);
    if (err) return false;
    // A body without the list is not an empty list: taking it for one would
    // delete every rule. {"rules":[]} still clears them.
    if (!doc["rules"].is<JsonArray>()) return false;

    if (!_mutex) return false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;

    JsonArray rules = doc["rules"].as<JsonArray>();
    // The page gives a past value the unit of its rule's metric. Past values
    // of a rule that now watches another metric must not get the new unit.
    for (JsonObject o : rules) {
        const char* id     = o["id"] | "";
        const char* metric = o["expr"]["metric"] | "";
        for (int i = 0; i < _ruleCount; i++) {
            if (strcmp(_rules[i].id, id) != 0 || strcmp(_rules[i].metric, metric) == 0) continue;
            for (int h = 0; h < _histCount; h++) {
                if (strcmp(_history[h].rule_id, id) == 0) _history[h].changed = true;
            }
        }
    }

    _ruleCount = 0;
    for (JsonObject o : rules) {
        if (_ruleCount >= ALERT_MAX_RULES) break;
        if (_parseRule(o, _rules[_ruleCount])) {
            _ruleCount++;
        }
    }

    bool ok = _save();
    xSemaphoreGive(_mutex);
    return ok;
}

// ---------------------------------------------------------------------------
bool AlertEngine::snooze(const char* ruleId, uint32_t until_ts) {
    if (!_mutex) return false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;

    bool found = false;
    for (int i = 0; i < _ruleCount; i++) {
        if (strcmp(_rules[i].id, ruleId) == 0) {
            _rules[i].snooze_until  = until_ts;
            _rules[i].firing        = false;
            _rules[i].condFirstMetTs = 0;
            found = true;
            break;
        }
    }

    if (found) _save();
    xSemaphoreGive(_mutex);
    return found;
}

// ---------------------------------------------------------------------------
// Caller must hold _mutex.
bool AlertEngine::_save() const {
    if (!_fs) return false;

    JsonDocument doc;
    JsonArray rArr = doc["rules"].to<JsonArray>();
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& rule = _rules[i];
        JsonObject o = rArr.add<JsonObject>();
        o["id"]           = jsonCopy(rule.id);
        o["name"]         = jsonCopy(rule.name);
        o["enabled"]      = rule.enabled;
        o["snooze_until"] = rule.snooze_until;

        JsonObject expr = o["expr"].to<JsonObject>();
        expr["sensor"]     = jsonCopy(rule.sensor);
        expr["metric"]     = jsonCopy(rule.metric);
        expr["op"]         = jsonCopy(rule.op);
        expr["value"]      = rule.threshold;
        expr["duration_s"] = rule.duration_s;

        JsonArray acts = o["actions"].to<JsonArray>();
        if (rule.actions & ACTION_TOAST) acts.add("toast");
        if (rule.actions & ACTION_MQTT)  acts.add("mqtt");
    }
    // Persist history ring too so it survives reboots
    JsonArray hArr = doc["history"].to<JsonArray>();
    int start = (_histCount < ALERT_HISTORY_MAX) ? 0 : _histHead;
    for (int n = 0; n < _histCount; n++) {
        int idx = (start + n) % ALERT_HISTORY_MAX;
        const HistEntry& e = _history[idx];
        JsonObject ho = hArr.add<JsonObject>();
        ho["ts"]      = e.ts;
        ho["rule_id"] = jsonCopy(e.rule_id);
        ho["value"]   = e.value;
        ho["outcome"] = "fired";
        if (e.changed) ho["changed"] = true;
    }

    if (doc.overflowed()) return false;   // out of memory: values are missing

    // AUDIT 15.9: _save() runs on the web/async task — pass the global fsMutex so
    // atomicWrite serialises against StorageTask and all other FS writers.
    return atomicWrite(*_fs, _path, [&](File& f) -> bool {
        size_t want = measureJson(doc);
        size_t got  = serializeJson(doc, static_cast<Print&>(f));
        return got > 0 && got == want;
    }, fsMutex);
}
