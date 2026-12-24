#pragma once
#include "IExporter.h"
#include "../setup.h"
#include <ArduinoJson.h>
#include <FS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// ============================================================================
// ExportManager — registry of exporters + scheduling + dispatch with retry.
//
// WHEN and WHAT is configuration (platform_config.json → "export"):
//
//   "defaults": {                       // common to every exporter
//     "interval_ms": 300000,            // send every 5 min
//     "sensors": ["bme280_1","sds011"]  // sensor ids; [] or absent = all
//   },
//   "opensensemap": {
//     "enabled": true, ...,
//     "interval_ms": 0,                 // absent/0 = use defaults.interval_ms
//     "sensors": ["bme280_1"]           // absent = use defaults.sensors
//   }
//
// Readings are not forwarded one batch at a time any more. ExportTask calls
// ingest() for every reading, which keeps the LATEST value per sensor+metric.
// tick() then, for each exporter whose interval has elapsed, sends the values
// that changed since that exporter's previous send and belong to its selected
// sensors. So a long interval no longer means "whatever happened to be in the
// batch at that moment": every sensor that reported in the window is in it,
// including slow ones whose reading arrived minutes earlier.
//
// Streaming exporters (webhook) bypass all of this and see every reading in
// ingest() — threshold alerts are about the moment, not the interval.
// ============================================================================
class ExportManager {
public:
    static constexpr int MAX_EXPORTERS = 8;

    ~ExportManager() {
        for (int i = 0; i < _count; i++) {
            delete _exporters[i];
            _exporters[i] = nullptr;
        }
    }

    // Register an exporter instance (call before loadAndInit)
    bool addExporter(IExporter* exporter);

    // Load platform_config.json and call init() on each registered exporter
    bool loadAndInit(fs::FS& fs,
                     const char* cfgPath = "/platform_config.json");

    // Feed one reading (ExportTask, for every reading off exportQueue).
    void ingest(const SensorReading& r);

    // Send to every exporter whose interval has elapsed (ExportTask loop).
    void tick();

    // Set filesystem for spool files (call after the exporters are added) (#4.7)
    void setSpoolFS(fs::FS* fs);

    int count() const { return _count; }

    // The unit the latest reading of this metric came with; false when none
    // has yet. ExportTask only: it writes the table.
    bool latestUnit(const char* sensorId, const char* metric,
                    char* out, size_t cap) const;

    // True while an enabled exporter sends every reading (Webhook). Only then
    // is a reading that missed exportQueue lost to an exporter; the periodic
    // ones read the latest-value table, where the next reading replaces it.
    bool anyStreaming() const { return _anyStreaming; }
    const char* nameAt(int i) const { return _exporters[i]->getName(); }

private:
    using SensorIdList = char[EXPORT_MAX_SENSOR_FILTER][17];

    IExporter* _exporters[MAX_EXPORTERS] = {};
    int        _count = 0;

    // ── Schedule & selection (per exporter + common defaults) ──────────────
    // Zero until loadAndInit(): any non-zero initialiser here moves the
    // whole object from .bss to .data, i.e. a copy of it into flash.
    uint32_t     _defIntervalMs   = 0;

    // Sensor selections: one list per exporter, and the common one in the
    // last slot (DEF_SEL). _selOf[i] says which list exporter i uses.
    static constexpr int DEF_SEL = MAX_EXPORTERS;
    // A list is allocated the first time a config gives it a sensor, and
    // kept (ExportTask may be reading it while the web task reloads): nine
    // lists held from boot were 2.4 KB of a C3's heap, and most configs have
    // none.
    SensorIdList* _sensors[MAX_EXPORTERS + 1]    = {};
    uint8_t      _sensorCount[MAX_EXPORTERS + 1] = {};   // 0 = all sensors, SEL_NONE = none
    static constexpr uint8_t SEL_NONE = 0xFF;   // a list the heap had no room for
    uint8_t      _selOf[MAX_EXPORTERS]           = {};   // i or DEF_SEL
    uint32_t     _nextDueMs[MAX_EXPORTERS]   = {};
    bool         _scheduled[MAX_EXPORTERS]   = {};
    volatile bool _anyStreaming = false;
    uint32_t     _sentSeq[MAX_EXPORTERS]     = {};   // last table seq sent
    uint32_t     _backoffMs[MAX_EXPORTERS]   = {};   // 429 back-off, 0 = none
    uint32_t     _spoolOff[MAX_EXPORTERS]    = {};   // spool bytes already sent
    // The spool's own 429 back-off. A 429 on a spool batch delays only the
    // backlog: the live send that went through before it must not reset it,
    // or the back-off never grew past a minute and the spool never drained.
    uint32_t     _spoolBackoffMs[MAX_EXPORTERS] = {};
    uint32_t     _spoolDueMs[MAX_EXPORTERS]     = {};
    uint8_t      _spoolReadFails[MAX_EXPORTERS] = {};   // reads in a row that failed
    uint8_t      _unconfirmedRun[MAX_EXPORTERS] = {};   // live sends in a row with no reply
    uint32_t     _lastSnapFailMs = 0;                // rate-limits that log line
    uint32_t     _lastTableFullMs = 0;
    uint16_t     _tableFullDrops  = 0;

    // ── Latest value per sensor+metric ─────────────────────────────────────
    // On the heap, allocated the first time a config enables a periodic
    // exporter and never freed (ExportTask may be reading it while the web
    // task reloads). As a member it was ~9.6 KB of static RAM on every
    // device, most of which export nothing — a lot on a C3.
    struct LatestSlot {
        SensorReading r;
        uint32_t      seq;      // 0 = empty slot (calloc'd)
    };
    LatestSlot* volatile _latest = nullptr;   // EXPORT_LATEST_SLOTS entries
    uint32_t             _seq    = 0;

    fs::FS*  _spoolFS  = nullptr;
    static constexpr uint32_t MAX_SPOOL_BYTES = 32768;  // 32 KB per exporter

    bool   _accepts(int idx, const char* sensorId) const;
    bool   _pending(int idx, const LatestSlot& s, uint32_t since) const;
    uint32_t _sentByAll() const;
    SensorReading* _buildSnapshot(int idx, size_t& n);
    void   _parseSensorList(JsonVariantConst v, int list);

    bool _sendWithRetry(int idx, IExporter* exp,
                        const SensorReading* readings, size_t count);
    void _spoolBatch(IExporter* exp,
                     const SensorReading* readings, size_t count);
    bool _drainSpool(int idx, IExporter* exp);
    void _drainSpoolStep(int idx, IExporter* exp);
    void _forgetSpoolOffset(const IExporter* exp);
    void _setSpoolOff(int idx, uint32_t off);
    int  _indexOf(const IExporter* exp) const;
    void _throttle(int idx, IExporter* exp);
};

// Global singleton
extern ExportManager exportManager;
