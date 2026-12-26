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
#include "../pipeline/DataPipeline.h"   // global fsMutex — serialise FS writes
#include <new>
#ifdef EXPORT_MQTT_ENABLED
#include "../export/MqttExporter.h"
#endif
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
    if (!_loadRules(doc["rules"].as<JsonArray>(), false))
        Log.println("[AlertEngine] no memory for the rules");

    // Restore persisted history ring so alert history survives reboots
    _histHead  = 0;
    _histCount = 0;
    JsonArray hist = doc["history"].as<JsonArray>();
    for (JsonObject ho : hist) {
        if (_histCount >= ALERT_HISTORY_MAX) break;
        HistEntry& e = _history[_histHead];
        e.ts    = ho["ts"]    | (uint32_t)0;
        e.values = AlertValues();
        e.changed = ho["changed"] | false;
        JsonArrayConst vs = ho["values"];
        for (JsonVariantConst v : vs)
            if (e.values.n < ALERT_MAX_CONDS) e.values.v[e.values.n++] = v | 0.0f;
        if (e.values.n == 0) e.values.v[e.values.n++] = ho["value"] | 0.0f;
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
// Whether these conditions can ever be met.
static bool canHold(const AlertCond* c, int n) {
    for (int i = 0; i < n; i++)
        if (c[i].op == AOP_NEVER || !c[i].sensor[0] ||
            (!c[i].metric[0] && c[i].op != AOP_QUIET) ||
            ((alertOpIsChange(c[i].op) || c[i].op == AOP_QUIET) && !(c[i].value > 0.0f))) return false;
    return true;
}

// The rules in `arr` in place of the ones held. Nothing changes when there is
// no memory for them. A `posted` list is also saved, and nothing changes when
// that fails or when one of its rules cannot be taken: a rule left out of the
// list would be gone.
// A rule whose conditions stay as they were keeps its state: turning one rule
// off must not raise the alerts of the others again.
bool AlertEngine::_loadRules(JsonArray arr, bool posted) {
    int n = (int)arr.size();
    if (n > ALERT_MAX_RULES) {
        if (posted) return false;
        n = ALERT_MAX_RULES;
    }
    Rule* next = n ? new (std::nothrow) Rule[n] : nullptr;
    if (n && !next) return false;

    int count = 0;
    for (JsonObjectConst o : arr) {
        if (count >= n) break;
        Rule& r = next[count];
        r = Rule();
        if (!_parseRule(o, r) || (posted && !canHold(r.cond, r.conds))) {
            if (posted) { delete[] next; return false; }
            continue;
        }
        count++;
        for (int i = 0; i < _ruleCount; i++) {
            const Rule& was = _rules[i];
            if (strcmp(was.id, r.id) != 0) continue;
            r.lastFiredTs = was.lastFiredTs;
            bool same = r.enabled && was.enabled && r.conds == was.conds &&
                        r.duration_s == was.duration_s;
            for (int c = 0; same && c < r.conds; c++) same = r.cond[c].same(was.cond[c]);
            if (!same) break;
            for (int c = 0; c < r.conds; c++) r.cond[c] = was.cond[c];
            r.condFirstMetTs = was.condFirstMetTs;
            r.firing         = was.firing;
            break;
        }
    }
    // The page words a past value by its rule's conditions. Past values of a
    // rule that now measures something else must not get the new words.
    static_assert(ALERT_HISTORY_MAX <= 32, "one bit each in `marked`");
    uint32_t marked = 0;
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& was = _rules[i];
        for (int k = 0; k < count; k++) {
            const Rule& r = next[k];
            if (strcmp(was.id, r.id) != 0) continue;
            bool same = r.conds == was.conds;
            for (int c = 0; same && c < r.conds; c++) same = r.cond[c].measuresLike(was.cond[c]);
            for (int h = 0; !same && h < _histCount; h++)
                if (strcmp(_history[h].rule_id, was.id) == 0 && !_history[h].changed) {
                    _history[h].changed = true;
                    marked |= 1u << h;
                }
            break;
        }
    }
    Rule*     old      = _rules;
    const int oldCount = _ruleCount;
    _rules     = next;
    _ruleCount = count;
    if (posted && !_save()) {
        _rules     = old;
        _ruleCount = oldCount;
        for (int h = 0; h < _histCount; h++)
            if (marked & (1u << h)) _history[h].changed = false;
        delete[] next;
        return false;
    }
    delete[] old;
    _trendsMissing = !_syncTrends();
    if (_trendsMissing) Log.println("[AlertEngine] no memory for a change condition yet");
    return true;
}

// ---------------------------------------------------------------------------
static void parseCond(JsonObjectConst o, AlertCond& c) {
    strncpy(c.sensor, o["sensor"] | "", sizeof(c.sensor) - 1);
    strncpy(c.metric, o["metric"] | "", sizeof(c.metric) - 1);
    c.op    = alertOpParse(o["op"] | ">");
    c.value = o["value"] | 0.0f;
    if (c.op == AOP_QUIET) c.metric[0] = '\0';   // any of them is a sign of life
    if (alertOpIsChange(c.op)) {
        const uint32_t w = o["window_s"] | ALERT_MAX_WINDOW_S;
        c.windowS = (uint16_t)(w < ALERT_SLOT_S         ? ALERT_SLOT_S
                               : w > ALERT_MAX_WINDOW_S ? ALERT_MAX_WINDOW_S : w);
    }
}

static void condToJson(JsonObject o, const AlertCond& c) {
    o["sensor"] = jsonCopy(c.sensor);
    o["metric"] = jsonCopy(c.metric);
    o["op"]     = ALERT_OP_NAMES[c.op];
    o["value"]  = c.value;
    if (alertOpIsChange(c.op)) o["window_s"] = c.windowS;
}

// ---------------------------------------------------------------------------
// "expr" is the first condition and "and" the others, so a rule with one is
// written as it always was. False for a rule with no id or with more
// conditions than there is room for: without some of them it would fire when
// it should not.
bool AlertEngine::_parseRule(JsonObjectConst o, Rule& r) const {
    const char* id = o["id"] | "";
    if (!id[0]) return false;
    // Anything but a list there would read as no further conditions.
    if (!o["and"].isNull() && !o["and"].is<JsonArrayConst>()) return false;
    JsonArrayConst more = o["and"];
    if (more.size() >= (size_t)ALERT_MAX_CONDS) return false;

    strncpy(r.id,     id,               sizeof(r.id)     - 1);
    strncpy(r.name,   o["name"] | id,   sizeof(r.name)   - 1);
    r.enabled      = o["enabled"] | false;
    r.snooze_until = o["snooze_until"] | (uint32_t)0;

    JsonObjectConst expr = o["expr"];
    r.duration_s = expr["duration_s"] | (uint32_t)0;
    parseCond(expr, r.cond[0]);
    r.conds = 1;
    for (JsonObjectConst c : more) parseCond(c, r.cond[r.conds++]);

    r.actions = _parseActions(o["actions"].as<JsonArrayConst>());
    if (r.actions == 0) r.actions = ACTION_TOAST;  // default

    return true;
}

// ---------------------------------------------------------------------------
void AlertEngine::_ruleToJson(JsonObject o, const Rule& rule) const {
    o["id"]           = jsonCopy(rule.id);
    o["name"]         = jsonCopy(rule.name);
    o["enabled"]      = rule.enabled;
    o["snooze_until"] = rule.snooze_until;

    JsonObject expr = o["expr"].to<JsonObject>();
    condToJson(expr, rule.cond[0]);
    expr["duration_s"] = rule.duration_s;
    if (rule.conds > 1) {
        JsonArray more = o["and"].to<JsonArray>();
        for (int c = 1; c < rule.conds; c++) condToJson(more.add<JsonObject>(), rule.cond[c]);
    }

    JsonArray acts = o["actions"].to<JsonArray>();
    if (rule.actions & ACTION_TOAST) acts.add("toast");
    if (rule.actions & ACTION_MQTT)  acts.add("mqtt");
    if (rule.actions & ACTION_KINDLE) acts.add("kindle");
}

// Oldest first. "value" is the first condition's; "values" has them all, when
// there are more.
void AlertEngine::_histToJson(JsonArray arr) const {
    int start = (_histCount < ALERT_HISTORY_MAX)
                ? 0
                : _histHead;   // oldest slot when ring is full
    for (int n = 0; n < _histCount; n++) {
        const HistEntry& e = _history[(start + n) % ALERT_HISTORY_MAX];
        JsonObject ho = arr.add<JsonObject>();
        ho["ts"]      = e.ts;
        ho["rule_id"] = jsonCopy(e.rule_id);
        alertValuesToJson(ho, e.values);
        ho["outcome"] = "fired";
        if (e.changed) ho["changed"] = true;
    }
}

void alertValuesToJson(JsonObject o, const AlertValues& v) {
    o["value"] = v.v[0];
    if (v.n < 2) return;
    JsonArray arr = o["values"].to<JsonArray>();
    for (int i = 0; i < v.n; i++) arr.add(v.v[i]);
}

// ---------------------------------------------------------------------------
AlertTrend* AlertEngine::_trendFor(const char* sensor, const char* metric) const {
    for (AlertTrend& t : _trends)
        if (t.is(sensor, metric)) return &t;
    return nullptr;
}

// False when there is no memory for one of them: evaluate() tries again with
// the next reading.
bool AlertEngine::_syncTrends() {
    for (AlertTrend& t : _trends) {
        bool wanted = false;
        for (int i = 0; i < _ruleCount && !wanted; i++)
            for (int c = 0; c < _rules[i].conds && !wanted; c++)
                wanted = alertOpIsChange(_rules[i].cond[c].op) &&
                         t.is(_rules[i].cond[c].sensor, _rules[i].cond[c].metric);
        t.used = wanted;
    }
    for (int i = 0; i < _ruleCount; i++) {
        for (int c = 0; c < _rules[i].conds; c++) {
            const AlertCond& k = _rules[i].cond[c];
            if (!alertOpIsChange(k.op) || !k.sensor[0] || _trendFor(k.sensor, k.metric)) continue;
            AlertTrend* t = _trends.claim([](const AlertTrend& x) { return !x.used; });
            if (!t) return false;
            *t = AlertTrend();
            memcpy(t->sensor, k.sensor, sizeof(t->sensor));
            memcpy(t->metric, k.metric, sizeof(t->metric));
            t->used = true;
        }
    }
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
        if (strcmp(s, "kindle")  == 0) mask |= ACTION_KINDLE;
    }
    return mask;
}

// ---------------------------------------------------------------------------
void AlertEngine::evaluate(const SensorReading& r, uint32_t nowTs) {
    if (!_mutex || isnan(r.value)) return;   // no reading: nothing is newer for it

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

        if (_trendsMissing) _trendsMissing = !_syncTrends();
        AlertTrend* trend = _trendFor(r.sensorId, r.metric);
        if (trend) trend->add(r.value, nowTs);

        for (int i = 0; i < _ruleCount; i++) {
            Rule& rule = _rules[i];
            // Any reading may end an alert, not only the rule's own: that is
            // how one whose sensor has gone quiet does not stay up for good.
            bool own = false, all = true;
            for (int c = 0; c < rule.conds; c++) {
                AlertCond& k = rule.cond[c];
                if (k.op == AOP_QUIET) { if (strcmp(k.sensor, r.sensorId) == 0) k.heard(); }
                else if (k.is(r.sensorId, r.metric)) { k.feed(r.value, nowTs, trend); own = true; }
                if (!k.holds(nowTs)) all = false;
            }
            _settle(rule, all, own, nowTs);
        }

        stagedCount = _pendingMqttCount;
        if (stagedCount > PENDING_MQTT_MAX) stagedCount = PENDING_MQTT_MAX;
        _pendingMqtt      = nullptr;    // the array goes out of scope with this call
        _pendingMqttCount = 0;
    } // _mutex released

    _sendMqtt(stagedMqtt, stagedCount);
}

// ---------------------------------------------------------------------------
void AlertEngine::tick(uint32_t nowMs, uint32_t nowTs) {
    if (!_mutex || nowMs - _lastTickMs < ALERT_TICK_MS) return;

    SensorReading stagedMqtt[PENDING_MQTT_MAX];   // as in evaluate()
    int           stagedCount = 0;
    {
        MutexGuard g(_mutex, pdMS_TO_TICKS(5));
        if (!g.isLocked()) return;                // the next turn makes up for it

        const uint32_t s = (nowMs - _lastTickMs) / 1000;
        _lastTickMs += s * 1000;
        if (nowTs < 1000000000u) return;          // no clock yet

        _pendingMqtt      = stagedMqtt;
        _pendingMqttCount = 0;
        for (int i = 0; i < _ruleCount; i++) {
            Rule& rule = _rules[i];
            bool quiet = false, all = true;
            for (int c = 0; c < rule.conds; c++) {
                AlertCond& k = rule.cond[c];
                if (k.op == AOP_QUIET) { k.addQuiet(s); quiet = true; }
                if (!k.holds(nowTs)) all = false;
            }
            if (quiet) _settle(rule, all, true, nowTs);
        }
        stagedCount       = _pendingMqttCount;
        _pendingMqtt      = nullptr;
        _pendingMqttCount = 0;
    } // _mutex released
    _sendMqtt(stagedMqtt, stagedCount);
}

// ---------------------------------------------------------------------------
// End the rule's alert, or raise it once `all` its conditions have held long
// enough. Only news about one of its own sensors may raise it (`mayStart`).
// Caller holds _mutex.
void AlertEngine::_settle(Rule& rule, bool all, bool mayStart, uint32_t nowTs) {
    if (!rule.enabled) return;
    if (rule.snooze_until && nowTs < rule.snooze_until) return;
    if (!all) {
        rule.condFirstMetTs = 0;
        rule.firing         = false;
        return;
    }
    if (!mayStart) return;
    if (rule.condFirstMetTs == 0) rule.condFirstMetTs = nowTs;
    if (!rule.firing && alertSecs(nowTs, rule.condFirstMetTs) >= (int64_t)rule.duration_s) {
        rule.firing      = true;
        rule.lastFiredTs = nowTs;
        _dispatch(rule, nowTs);
    }
}

// Handed to ExportTask, which owns the MQTT connection.
void AlertEngine::_sendMqtt(const SensorReading* staged, int n) {
#ifdef EXPORT_MQTT_ENABLED
    for (int i = 0; g_mqttExporter && i < n; i++)
        if (!g_mqttExporter->queueAlert(staged[i]))
            Log.println("[AlertEngine] MQTT alert not queued");
#else
    (void)staged; (void)n;
#endif
}

// ---------------------------------------------------------------------------
// `firing` is as of the last reading of any sensor; with all of them quiet
// nothing has ended it.
bool AlertEngine::_fires(const Rule& r, uint32_t nowTs) {
    if (!r.enabled || !r.firing || nowTs < r.snooze_until) return false;
    for (int c = 0; c < r.conds; c++)
        if (!r.cond[c].holds(nowTs)) return false;
    return true;
}

// ---------------------------------------------------------------------------
bool AlertEngine::firingRule(const char* sensor, const char* metric, uint32_t nowTs,
                             AlertCond& out) const {
    if (!_mutex) return false;
    MutexGuard g(_mutex, pdMS_TO_TICKS(100));
    if (!g.isLocked()) return false;
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& r = _rules[i];
        if (!_fires(r, nowTs)) continue;
        for (int c = 0; c < r.conds; c++) {
            if (!r.cond[c].is(sensor, metric)) continue;
            out = r.cond[c];
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
int AlertEngine::showing(uint32_t nowTs, AlertShown* out, int max) const {
    if (!_mutex) return 0;
    MutexGuard g(_mutex, pdMS_TO_TICKS(100));
    if (!g.isLocked()) return 0;
    int n = 0;
    for (int i = 0; i < _ruleCount; i++) {
        const Rule& r = _rules[i];
        if (!(r.actions & ACTION_KINDLE) || !_fires(r, nowTs)) continue;
        // Into its place among those found so far, the newest first.
        int at = n < max ? n : max;
        while (at > 0 && out[at - 1].since < r.lastFiredTs) {
            if (at < max) out[at] = out[at - 1];
            at--;
        }
        if (at < max) {
            memcpy(out[at].name, r.name, sizeof(out[at].name));
            out[at].cond  = r.cond[0];
            out[at].since = r.lastFiredTs;
        }
        n++;
    }
    return n;
}

// ---------------------------------------------------------------------------
AlertValues AlertEngine::_measured(const Rule& rule) {
    AlertValues v;
    for (; v.n < rule.conds; v.n++) v.v[v.n] = rule.cond[v.n].last;
    return v;
}

// ---------------------------------------------------------------------------
void AlertEngine::_dispatch(const Rule& rule, uint32_t ts) {
    // NOTE: called with _mutex held — keep quick, no blocking I/O
    _appendHistory(rule, ts);

    if (rule.actions & ACTION_TOAST) {
        _pushToast(rule, ts);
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
            ar.value     = rule.cond[0].last;
            ar.timestamp = ts;
            ar.quality   = QUALITY_GOOD;
        }
    }
#endif
}

// ---------------------------------------------------------------------------
void AlertEngine::_pushToast(const Rule& rule, uint32_t ts) {
    AlertToast& t = _toasts[_toastHead];
    strncpy(t.rule_id, rule.id,   sizeof(t.rule_id) - 1);
    strncpy(t.name,    rule.name, sizeof(t.name)    - 1);
    t.values = _measured(rule);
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
void AlertEngine::_appendHistory(const Rule& rule, uint32_t ts) {
    HistEntry& e = _history[_histHead];
    e.ts    = ts;
    e.values = _measured(rule);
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
void AlertEngine::toJson(JsonDocument& doc, uint32_t nowTs) const {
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
        _ruleToJson(o, rule);
        o["firing"]      = nowTs ? _fires(rule, nowTs) : rule.firing;
        o["last_fired"]  = rule.lastFiredTs;
    }
    _histToJson(doc["history"].to<JsonArray>());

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

    bool ok = _loadRules(doc["rules"].as<JsonArray>(), true);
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
    for (int i = 0; i < _ruleCount; i++) _ruleToJson(rArr.add<JsonObject>(), _rules[i]);
    // Persist history ring too so it survives reboots
    _histToJson(doc["history"].to<JsonArray>());

    if (doc.overflowed()) return false;   // out of memory: values are missing

    // AUDIT 15.9: _save() runs on the web/async task; the global fsMutex
    // serialises it against StorageTask and all other FS writers.
    return jsonToFileAtomic(*_fs, _path, doc, fsMutex);
}
