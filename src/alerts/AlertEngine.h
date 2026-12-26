#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "../core/SensorTypes.h"
#include "../core/LazySlots.h"
#include "AlertCond.h"

// ============================================================================
// AlertEngine — rule-based alert evaluation for IoT sensor readings.
//
// Rules are persisted in /alerts.json on LittleFS.  evaluate() is called
// from ProcessingTask after every successful sensor read, tick() between them.
// A rule has one to three conditions (AlertCond.h), each on a reading, on how
// far it has moved within a window, or on its sensor being silent.  When all of
// them have held at the same time for at least `duration_s` seconds, actions
// are dispatched:
//   ACTION_TOAST   → pushed to an in-memory toast ring buffer (GET /api/alerts/toasts)
//   ACTION_MQTT    → published to <prefix>/alerts/<rule_id> via MqttExporter
//   ACTION_KINDLE  → its name across the top of the Kindle page for as long as
//                    it is firing: nothing is dispatched, the page asks (showing())
//
// Thread safety: evaluate() is called from the ProcessingTask FreeRTOS task;
// load/save/snooze/toJson/fromJson are called from the AsyncWebServer task.
// A SemaphoreHandle_t guards shared state (rules + history).
// ============================================================================

constexpr int ALERT_MAX_RULES    = 8;   // max simultaneous rules
constexpr int ALERT_HISTORY_MAX  = 16;  // in-RAM history ring
constexpr int ALERT_TOAST_MAX    = 8;   // in-RAM toast ring
constexpr uint32_t ALERT_TICK_MS = 10000;

// Action bitmask values
constexpr uint8_t ACTION_TOAST   = 0x01;
constexpr uint8_t ACTION_MQTT    = 0x02;
constexpr uint8_t ACTION_KINDLE  = 0x04;

/// What the conditions of a rule measured when it fired, in their order.
struct AlertValues {
    float   v[ALERT_MAX_CONDS] = {};
    uint8_t n = 0;
};

/// A rule that is firing now, for a page that shows it for as long as it is.
struct AlertShown {
    char      name[48] = {};
    AlertCond cond;             ///< its first condition, with what it last measured
    uint32_t  since    = 0;
};

struct AlertToast {
    char     rule_id[24];
    char     name[48];
    AlertValues values;
    uint32_t ts;
};

class AlertEngine {
public:
    AlertEngine();
    /// Never runs on the device; it keeps a host test's leak check clean.
    ~AlertEngine() { delete[] _rules; }
    AlertEngine(const AlertEngine&) = delete;
    AlertEngine& operator=(const AlertEngine&) = delete;

    // Called once from setup() after LittleFS is mounted.
    bool begin(fs::FS& fs, const char* path = "/alerts.json");

    // Called from ProcessingTask for every incoming SensorReading.
    // Evaluates all enabled, non-snoozed rules against the reading.
    void evaluate(const SensorReading& r, uint32_t nowTs);

    // Called from ProcessingTask on every turn of its loop, readings or none:
    // counts how long the sensors that "no data" conditions are about have been
    // silent, every ALERT_TICK_MS, and raises their alerts. `nowMs` is millis().
    // Counting starts over with a restart, and waits for the clock to be set:
    // until then no reading reaches evaluate() either.
    void tick(uint32_t nowMs, uint32_t nowTs);

    // Serialise current state (rules + history) for GET /api/alerts.
    // `nowTs`: with it a rule whose sensors have all gone quiet is not firing.
    void toJson(JsonDocument& doc, uint32_t nowTs = 0) const;

    // Replace rules from a POST body (whole-document JSON replace).
    // Saves to LittleFS immediately.  Returns false on parse error.
    bool fromJson(const uint8_t* body, size_t len);

    // Snooze one rule by id until `until_ts` (unix ts; 0 = clear snooze).
    bool snooze(const char* ruleId, uint32_t until_ts);

    // Whether a rule with a condition on this very sensor and metric is firing
    // now, and that condition into `out`. `firing` alone
    // does not answer that: evaluate() leaves a rule it skips, snoozed or
    // switched off, as it was. A sensor that has gone quiet leaves its rule
    // firing too, and that is the caller's to know.
    bool firingRule(const char* sensor, const char* metric, uint32_t nowTs,
                    AlertCond& out) const;

    // The rules firing now that have ACTION_KINDLE, the newest first: `max` of
    // them at most into `out`, and how many there are in all.
    int showing(uint32_t nowTs, AlertShown* out, int max) const;

    // Toast queue — consumed by GET /api/alerts/toasts endpoint.
    bool popToast(AlertToast& out);
    bool hasToasts() const;

    // Returns false if begin() was never called successfully (mutex is null).
    // Callers can check this to surface an error in the UI rather than silently
    // returning empty data.
    bool isHealthy() const { return _mutex != nullptr; }

private:
    // ---- Rule ---------------------------------------------------------------
    struct Rule {
        char     id[24]     = {};
        char     name[48]   = {};
        AlertCond cond[ALERT_MAX_CONDS];
        uint8_t  conds      = 1;      // how many of them are used
        uint32_t duration_s = 0;
        uint8_t  actions    = ACTION_TOAST;
        bool     enabled    = false;
        uint32_t snooze_until = 0;
        // Evaluation state (not persisted)
        uint32_t condFirstMetTs = 0;  // unix ts since when all conditions have held
        bool     firing         = false;
        uint32_t lastFiredTs    = 0;
    };

    // ---- History entry ------------------------------------------------------
    struct HistEntry {
        uint32_t ts       = 0;
        char     rule_id[24] = {};
        AlertValues values;
        bool     changed  = false;   // the rule has measured something else since
    };

    // ---- State --------------------------------------------------------------
    // Exactly as many as there are: eight at full size would be 2 KB of RAM
    // from boot. A new list is built whole before it takes the old one's place.
    Rule*     _rules     = nullptr;
    int       _ruleCount = 0;

    // The histories that conditions on a change need, one per sensor and
    // metric, made when a rule first asks for one.
    LazySlots<AlertTrend, ALERT_MAX_RULES * ALERT_MAX_CONDS> _trends;

    HistEntry _history[ALERT_HISTORY_MAX];
    int       _histHead  = 0;   // next write position
    int       _histCount = 0;

    AlertToast _toasts[ALERT_TOAST_MAX];
    int        _toastHead = 0;
    int        _toastTail = 0;

    fs::FS*    _fs       = nullptr;
    char       _path[32] = "/alerts.json";

    SemaphoreHandle_t _mutex = nullptr;

    // R14 / AUDIT 15.8: pending MQTT alerts to drain WITHOUT _mutex held.
    // _dispatch (called under lock) stages the SensorReading here; the
    // evaluate() caller drains the buffer after releasing the mutex so
    // the seconds-long MQTT publish never holds the alert lock.
    // Sized for the worst case where every rule fires in one evaluate
    // call; in practice 1-2 fire per pass.
    // The array is evaluate()'s own, on its stack: this points at it while
    // evaluate() or tick() holds _mutex and is null otherwise. A member array of its
    // own was 576 B of RAM, copied into that stack array on every call.
    static constexpr int PENDING_MQTT_MAX = 8;
    SensorReading* _pendingMqtt      = nullptr;
    int            _pendingMqttCount = 0;

    // ---- Helpers ------------------------------------------------------------
    AlertTrend* _trendFor(const char* sensor, const char* metric) const;
    void  _settle(Rule& rule, bool all, bool mayStart, uint32_t nowTs);
    static void _sendMqtt(const SensorReading* staged, int n);
    uint32_t _lastTickMs = 0;
    static bool _fires(const Rule& r, uint32_t nowTs);
    bool  _trendsMissing = false;  // one of them found no memory
    bool  _syncTrends();           // make and drop histories to fit _rules
    static AlertValues _measured(const Rule& rule);
    void  _dispatch(const Rule& rule, uint32_t ts);
    void  _pushToast(const Rule& rule, uint32_t ts);
    void  _appendHistory(const Rule& rule, uint32_t ts);
    bool  _loadRules(JsonArray arr, bool posted);
    void  _ruleToJson(JsonObject o, const Rule& rule) const;
    void  _histToJson(JsonArray arr) const;
    bool  _save() const;           // write _rules to _path; caller holds mutex
    bool  _parseRule(JsonObjectConst o, Rule& out) const;
    uint8_t _parseActions(JsonArrayConst arr) const;
};

/// `value`, and `values` when a rule has several conditions.
void alertValuesToJson(JsonObject o, const AlertValues& v);

// Global singleton — defined in AlertEngine.cpp
extern AlertEngine alertEngine;
