/**************************************************************************************************
 * PROJECT: ESP32 Multi-Sensor Water Usage Logger
 *          (version is defined in src/core/Config.h — VERSION_MAJOR/MINOR/PATCH;
 *           use getVersionString() at runtime, never hard-code here)
 * TARGET:  XIAO ESP32-C3 / ESP32-C3 Super Mini (RISC-V) / generic ESP32
 * AUTHOR:  Petko Georgiev
 *
 * МОДУЛНА СТРУКТУРА:
 *   src/setup.h                    – единствен файл за build-time конфигурация
 *   src/core/Config.h/.cpp         – структури, enums, константи, версия
 *   src/core/Globals.h/.cpp        – глобални променливи
 *   src/core/ModuleRegistry.h/.cpp – IModule регистър (WiFi, OTA, Theme, DataLog, Time)
 *   src/utils/Utils.h/.cpp         – помощни функции (format, sanitize, path)
 *   src/managers/ConfigManager.h/.cpp  – зареждане/запис на конфигурация
 *   src/managers/WiFiManager.h/.cpp    – WiFi, AP, NTP + safeWiFiShutdown()
 *   src/managers/StorageManager.h/.cpp – LittleFS / SD управление
 *   src/managers/RtcManager.h/.cpp     – DS1302, bootcount backup, wake reason
 *   src/managers/HardwareManager.h/.cpp – init pins, ISR, debounce
 *   src/managers/DataLogger.h/.cpp     – log buffer, flush to FS
 *   src/managers/OtaManager.h/.cpp     – OTA rollback, pending verify, auto-confirm
 *   src/sensors/SensorManager.h        – plugin-based multi-sensor registry
 *   src/sensors/plugins/*              – BME280, SDS011, DS18B20, WaterFlow, etc.
 *   src/pipeline/DataPipeline.h        – LTTB aggregation pipeline
 *   src/tasks/TaskManager.h            – FreeRTOS task orchestration
 *   src/export/ExportManager.h         – MQTT, HTTP, SensorCommunity, OpenSenseMap, Webhook
 *   src/web/WebServer.h/.cpp           – AsyncWebServer + failsafe PROGMEM UI
 *   src/web/ApiHandlers.h/.cpp         – REST API routes (/api/sensors, /api/ota, etc.)
 *   ESP_Logger.ino                     – setup() и loop()
 *
 * ИЗПОЛЗВАНИ БИБЛИОТЕКИ (Arduino Library Manager):
 *   ArduinoJson                 (B. Blanchon)     >= 7.0   -> Core
 *   ESPAsyncWebServer           (ESP32Async)      >= 3.12  -> WebServer
 *   AsyncTCP                    (ESP32Async)      >= 3.5   -> WebServer
 *     ^ the web server fork is load-bearing, not interchangeable: its
 *       locked SSE client list is what makes publishLiveEvent() safe to
 *       call from loop().  See the note beside lib_deps in platformio.ini.
 *
 * Всички сензорни драйвери (BME280, BME688, DS18B20, SDS011, PMS5003, SPS30, ENS160,
 * SGP30, SCD4x, VEML6075, VEML7700, BH1750, HC-SR04, ZMPT101B, ZMCT103C,
 * WaterFlow, Rain, Wind, Soil) са вградени mini drivers — НЕ изискват
 * допълнителни библиотеки. MQTT използва вграден lightweight клиент.
 *
 **************************************************************************************************/

// ============================================================================
// All build-time configuration (module toggles, pin defaults, debug flags,
// task tuning, application timeouts) lives in src/setup.h.
// Edit that single file to change what gets built and how it behaves.
// ============================================================================
#include "src/setup.h"
#include "src/core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)

#include <Arduino.h>
#include <esp_sleep.h>
#include <esp_system.h>     // esp_reset_reason()
#include <WiFi.h>           // for WiFi.setSleep() in continuous mode
#include <LittleFS.h>       // setSpoolFS(&LittleFS) — no longer pulled via Globals.h

#include "src/core/Globals.h"
#include "src/core/BoardProfiles.h"   // R11: pin-rules registry loaded after initStorage
#include "src/core/EventLog.h"        // the one diagnostic log, and its rename
#include "src/core/HeapWatch.h"       // low heap / lost readings in the event log
#include "src/core/ModuleRegistry.h"  // Pass 5: unified module registry (phase 1 = empty)
#include "src/modules/WiFiModule.h"    // Pass 5 phase 2
#include "src/modules/OtaModule.h"     // Pass 5 phase 2
#include "src/modules/ThemeModule.h"   // Pass 5 phase 2
#include "src/modules/DataLogModule.h" // Pass 5 phase 2b
#include "src/modules/TimeModule.h"    // Pass 5 phase 2b
#include "src/modules/UsbCdcModule.h"       // global usbCdc (USB-CDC NVS pref)
#include "src/modules/UsbCdcConfigModule.h" // IModule adapter for the manager
#ifdef MODULE_HEATER_ENABLED
#  include "src/modules/HeaterModule.h"     // enclosure heater (actuator)
#endif
#ifdef MODULE_FORECAST_ENABLED
#  include "src/modules/ForecastModule.h"   // HTTPS weather forecast
#endif
#ifdef FEATURE_KINDLE_DASHBOARD
#  include "src/web/KindleDashboard.h"      // GET /kindle (e-ink dashboard)
#  include "src/pipeline/TrendStore.h"       // the 24-hour chart, across a reboot
#endif
#ifdef FEATURE_ESPNOW_INGEST
#  include "src/espnow/EspNowIngest.h"      // battery nodes over ESP-NOW
#endif
#ifdef FEATURE_REMOTE_NODES
#  include "src/web/NodeCfgApi.h"           // node config: discovery, handover
#endif
#include "src/managers/ConfigManager.h"
#include "src/managers/HardwareManager.h"
#include "src/managers/StorageManager.h"
#include "src/managers/RtcManager.h"
#include "src/managers/WiFiManager.h"
#include "src/managers/DataLogger.h"
#include "src/storage/Datalog.h"      // datalogColsBegin, datalogFlushAndWait
#include "src/managers/OtaManager.h"
#include "src/web/WebServer.h"    // setupWebServer()
#include "src/utils/Utils.h"
#include "src/utils/CpuFreq.h"        // cpuActiveMhzFor (web-active CPU speed)

// ── Platform v5.0 — multi-sensor modules (compiled in only when needed) ──────
#include "src/sensors/SensorManager.h"
// Existing sensors (upgraded) — each guarded by setup.h toggles
#ifdef SENSOR_BME280_ENABLED
#  include "src/sensors/plugins/BME280Sensor.h"
#endif
#ifdef FEATURE_REMOTE_NODES
#  include "src/sensors/plugins/RemoteNodeSensor.h"
#endif
#ifdef SENSOR_SDS011_ENABLED
#  include "src/sensors/plugins/SDS011Sensor.h"
#endif
#ifdef SENSOR_PMS5003_ENABLED
#  include "src/sensors/plugins/PMS5003Sensor.h"
#endif
#ifdef SENSOR_SPS30_ENABLED
#  include "src/sensors/plugins/SPS30Sensor.h"
#endif
#ifdef SENSOR_WATERFLOW_ENABLED
#  include "src/sensors/plugins/WaterFlowSensor.h"   // replaces YFS201Sensor (YF-S201 + YF-S403)
#endif
#ifdef SENSOR_ENS160_ENABLED
#  include "src/sensors/plugins/ENS160Sensor.h"
#endif
#ifdef SENSOR_SGP30_ENABLED
#  include "src/sensors/plugins/SGP30Sensor.h"
#endif
#ifdef SENSOR_RAIN_ENABLED
#  include "src/sensors/plugins/RainSensor.h"
#endif
#ifdef SENSOR_WIND_ENABLED
#  include "src/sensors/plugins/WindSensor.h"
#endif
// New sensors
#ifdef SENSOR_VEML6075_ENABLED
#  include "src/sensors/plugins/VEML6075Sensor.h"
#endif
#ifdef SENSOR_VEML7700_ENABLED
#  include "src/sensors/plugins/VEML7700Sensor.h"
#endif
#ifdef SENSOR_BH1750_ENABLED
#  include "src/sensors/plugins/BH1750Sensor.h"
#endif
#ifdef SENSOR_SOIL_ENABLED
#  include "src/sensors/plugins/SoilMoistureSensor.h"
#endif
#ifdef SENSOR_SCD4X_ENABLED
#  include "src/sensors/plugins/SCD4xSensor.h"
#endif
#ifdef SENSOR_BME688_ENABLED
#  include "src/sensors/plugins/BME688Sensor.h"
#endif
#ifdef SENSOR_HCSR04_ENABLED
#  include "src/sensors/plugins/HCSR04Sensor.h"
#endif
#ifdef SENSOR_DS18B20_ENABLED
#  include "src/sensors/plugins/DS18B20Sensor.h"
#endif
#ifdef SENSOR_ZMPT101B_ENABLED
#  include "src/sensors/plugins/ZMPT101BSensor.h"
#endif
#ifdef SENSOR_ZMCT103C_ENABLED
#  include "src/sensors/plugins/ZMCT103CSensor.h"
#endif
#include "src/pipeline/DataPipeline.h"
#include "src/utils/MutexGuard.h"       // rtcMutex guards around the DS1302
#include "src/tasks/TaskManager.h"
#include "src/export/ExportManager.h"
#ifdef EXPORT_MQTT_ENABLED
#  include "src/export/MqttExporter.h"
#endif
#ifdef EXPORT_HTTP_ENABLED
#  include "src/export/HttpExporter.h"
#endif
#ifdef EXPORT_SENSORCOMMUNITY_ENABLED
#  include "src/export/SensorCommunityExporter.h"
#endif
#ifdef EXPORT_OPENSENSEMAP_ENABLED
#  include "src/export/OpenSenseMapExporter.h"
#endif
#ifdef EXPORT_WEBHOOK_ENABLED
#  include "src/export/WebhookExporter.h"
#endif
#include "src/web/ApiHandlers.h"
#include "src/serial/SerialProvisioner.h"
#include "src/alerts/AlertEngine.h"
#include "src/utils/JsonIO.h"          // deserializeJsonFile

// Phase 3 chaos/telemetry hooks — self-guarded headers that expand to no-ops
// unless ENABLE_CHAOS_TELEMETRY / ENABLE_CHAOS_MONKEY are defined (only by the
// [env:chaos_simulator] build).  See tests/chaos/README.md.
#include "src/chaos/ChaosTelemetry.h"
#include "src/chaos/ChaosMonkey.h"

// ============================================================================
// PLATFORM MODE & SLEEP GLOBALS
// ============================================================================
// Active platform mode (set once in setup, read in loop). See PlatformMode in
// Config.h; storage in Globals.cpp, declared extern in Globals.h.
#ifdef EXPORT_MQTT_ENABLED
MqttExporter* g_mqttExporter = nullptr;  // for HA discovery + API access (external linkage — referenced from web/ApiHandlers.cpp)
#endif

// Continuous-mode idle power management
static bool     s_safeModeFromCrashes = false; // safe mode after a run of crashes

static uint32_t g_contIdleMs       = 300000; // ms idle before reducing power (5 min)
static uint8_t  g_contIdleCpuMhz   = 80;     // CPU MHz when idle (vs 160 when active)
static bool     g_contModemSleep   = true;   // enable WiFi modem sleep when idle

// Whether continuous mode may enable WiFi modem sleep at all.
//
// NOT the config flag, when FEATURE_ESPNOW_INGEST is compiled in.
// WIFI_PS_MIN_MODEM breaks ESP-NOW unicast — measured — while leaving
// broadcast working, which is the worst possible failure mode: pairing
// succeeds and then no reading ever arrives, with nothing in any log to say
// why. A mains-powered collector indoors loses nothing by never sleeping the
// modem.
//
// This was first written as an override inside the platform_config.json
// parser, which was wrong in a way that looked right: the parser returns early
// when the file has no "sleep" object and skips the block when it has no
// "sleep.continuous" one, so the commonest configuration of all — no sleep
// settings at all — kept the default of true and reached exactly the state the
// comment claimed was unreachable. Asking at the point of use is the only
// place no config shape can route around.
static inline bool modemSleepAllowed() {
#ifdef FEATURE_ESPNOW_INGEST
    return false;
#else
    return g_contModemSleep;
#endif
}
static uint32_t g_contLastActivity = 0;      // millis() of last tracked activity
static bool     g_contPowerReduced = false;  // true once idle power applied

// Hybrid-mode deep sleep (periodic timer wake for sensor readings)
static uint32_t g_hybridIdleMs    = 120000;  // ms idle in STATE_IDLE → deep sleep
static uint32_t g_hybridSleepMs   = 60000;   // deep sleep duration (ms)
static uint32_t g_hybridActiveMs  = 30000;   // active window on timer wake (ms)
static uint32_t g_hybridIdleStart = 0;       // millis() when STATE_IDLE began

// ============================================================================
// _doSleep() — graceful deep sleep
// Shuts down FreeRTOS tasks for continuous/hybrid before sleeping.
// ============================================================================
static void _doSleep() {
    // A new image that got as far as going to sleep in an orderly way is kept.
    // The bootloader treats every boot of an unconfirmed image as its last
    // chance, the wake from this sleep included, and a legacy or hybrid device
    // is never up for the 90 s OtaManager::tick() waits: without this, every
    // update of such a device would be undone at its first wake.
    OtaManager::confirmHealthyStop("sleep");

    // Give platform tasks a chance to finish current work
    if (g_platformMode != PLATFORM_LEGACY && TaskManager::running) {
        TaskManager::shutdown();
        delay(200);
    }
#ifdef FEATURE_KINDLE_DASHBOARD
    // RAM DOES NOT SURVIVE DEEP SLEEP, so the hour in progress goes with it
    // unless it is written first. trendStoreTick() only writes when an hour
    // rolls, which is right for a device left running and useless here — and
    // on the hybrid timer path loop() is never entered at all, so the tick
    // never runs and the chart was restored from flash at every wake and
    // never advanced past whatever the last restart happened to write.
    trendStoreSave();
#endif

    DBGLN("[Sleep] Deep sleep →");
    Serial.flush();
    delay(10);
    esp_deep_sleep_start();
}

// ============================================================================
// _loadSleepConfig() — read sleep settings from platform_config.json
// ============================================================================
static void _loadSleepConfig() {
    fs::FS* cfs = configFs();
    if (!cfs) return;
    File f = cfs->open("/platform_config.json", FILE_READ);
    if (!f) return;
    // Use a dedicated small doc — sleep section only needs ~256 bytes
    JsonDocument doc;
    DeserializationError err = deserializeJsonFile(doc, f);
    f.close();
    if (err) return;

    JsonObjectConst sl = doc["sleep"];
    if (sl.isNull()) return;

    JsonObjectConst cont = sl["continuous"];
    if (!cont.isNull()) {
        g_contIdleMs     = cont["idle_timeout_ms"] | (uint32_t)300000;
        g_contIdleCpuMhz = (uint8_t)(cont["idle_cpu_mhz"] | 80);
        g_contModemSleep = cont["modem_sleep"]      | true;
    }

    JsonObjectConst hyb = sl["hybrid"];
    if (!hyb.isNull()) {
        g_hybridIdleMs   = hyb["idle_before_sleep_ms"] | (uint32_t)120000;
        g_hybridSleepMs  = hyb["sleep_duration_ms"]    | (uint32_t)60000;
        g_hybridActiveMs = hyb["active_window_ms"]     | (uint32_t)30000;
    }
}

// ============================================================================
// _manageContinuousPower() — reduce CPU + enable modem sleep after idle
// Called every loop() iteration in continuous mode.
// ============================================================================
static void _manageContinuousPower() {
    // Reset activity clock on explicit external events
    if (g_contLastActivity == 0) g_contLastActivity = millis(); // init once

    // C2: web server activity restores full power.
    //
    // Signed difference, not `>`: both are raw millis() stamps, and across the
    // ~49.7-day rollover g_lastWebActivity wraps to a small number while
    // g_contLastActivity is still large — so for the following 49 days a web
    // request would no longer restore power, leaving somebody using the UI on
    // a throttled CPU with modem sleep on (which also breaks ESP-NOW unicast,
    // see setup.h).
    if ((int32_t)(g_lastWebActivity - g_contLastActivity) > 0) {
        g_contLastActivity = g_lastWebActivity;
        if (g_contPowerReduced) {
            setCpuFrequencyMhz(cpuActiveMhzFor(config.hardware.activeCpuMHz));
            WiFi.setSleep(false);
            g_contPowerReduced = false;
            DBGLN("[Sleep] Power restored (web activity)");
        }
    }

    uint32_t idleMs = millis() - g_contLastActivity;

    if (!g_contPowerReduced && idleMs >= g_contIdleMs) {
        // Throttle CPU and enable WiFi modem sleep
        setCpuFrequencyMhz(g_contIdleCpuMhz);
        if (modemSleepAllowed()) WiFi.setSleep(true);
        DBGF("[Sleep] Continuous idle %us → CPU=%uMHz modem_sleep=%d\n",
                      idleMs / 1000, g_contIdleCpuMhz, (int)modemSleepAllowed());
        g_contPowerReduced = true;
    }
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Detect operating mode from /platform_config.json
// ---------------------------------------------------------------------------
static PlatformMode _detectPlatformMode() {
    fs::FS* cfs = configFs();
    if (!cfs) return PLATFORM_LEGACY;
    File f = cfs->open("/platform_config.json", FILE_READ);
    if (!f) return PLATFORM_LEGACY;
    // A file that is there but cannot be read is a broken setting, not a
    // legacy device: legacy goes to deep sleep after two seconds, and the
    // Collector would be gone from the network until somebody holds a button.
    // Continuous keeps the web page up, where the file can be restored.
    // Use a filter so only the top-level "mode" key is parsed; the rest of
    // platform_config.json (sensors array, etc.) can be many KB and would
    // overflow a small document, returning NoMemory and silently falling back
    // to legacy mode even when continuous/hybrid is configured.
    JsonDocument   filter;
    filter["mode"] = true;
    JsonDocument  doc;
    if (deserializeJsonFile(doc, f, filter) != DeserializationError::Ok) {
        f.close();
        Log.println("[Setup] platform_config.json is unreadable - staying awake for the web page");
        return PLATFORM_CONTINUOUS;
    }
    f.close();
    const char* mode = doc["mode"] | "legacy";
    if (strcmp(mode, "continuous") == 0) return PLATFORM_CONTINUOUS;
    if (strcmp(mode, "hybrid")     == 0) return PLATFORM_HYBRID;
    return PLATFORM_LEGACY;
}

// ---------------------------------------------------------------------------
// Watchdog recovery log — write the reset reason to the diagnostic log.
// Appends one line per boot so resets can be diagnosed via the Files page.
// ---------------------------------------------------------------------------
static const char* _resetReasonStr(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:  return "POWER_ON";
        case ESP_RST_EXT:      return "EXT_RESET";
        case ESP_RST_SW:       return "SW_RESET";
        case ESP_RST_PANIC:    return "PANIC";
        case ESP_RST_INT_WDT:  return "INT_WDT";
        case ESP_RST_TASK_WDT: return "TASK_WDT";
        case ESP_RST_WDT:      return "WDT";
        case ESP_RST_DEEPSLEEP:return "DEEP_SLEEP";
        case ESP_RST_BROWNOUT: return "BROWNOUT";
        case ESP_RST_SDIO:     return "SDIO";
        default:               return "UNKNOWN";
    }
}

// The line a requested restart leaves behind: who asked for it and when, so a
// SW_RESET in the log has a cause next to it.
static void _logRestart() {
    char at[24];
    eventLogNow(at, sizeof(at));
    eventLogPrintf("boot#%u  restart  cause=%s  at=%s  up=%lus", (unsigned)bootCount,
                   g_restartCause[0] ? g_restartCause : "?", at,
                   (unsigned long)(millis() / 1000UL));
}

static void _writeResetLog() {
    if (!activeFS) return;
    esp_reset_reason_t reason = esp_reset_reason();
    // Every boot but a wake from deep sleep, which is routine. A power-on is
    // logged too: without it an unplugged Collector left only a gap in the
    // boot numbers.
    if (reason == ESP_RST_DEEPSLEEP) return;

    // The system clock survives a software reset, a panic and a watchdog
    // reset, so after one of those this is the real time of the boot (and,
    // within a second or two, of the crash). "?" when it was never set.
    char at[24];
    eventLogNow(at, sizeof(at));
    eventLogPrintf("boot#%u  reason=%s  at=%s", (unsigned)bootCount, _resetReasonStr(reason), at);
    DBGF("[WDT] Reset log entry: boot#%u reason=%s\n",
         (unsigned)bootCount, _resetReasonStr(reason));

    // After a crash, the last lines before it (the panic report included) are
    // in RTC memory, which the next power cut clears. Keep them in a file.
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT) {
        const char* tail = nullptr;
        const size_t n = logRingPrevTail(&tail);
        char head[64];
        snprintf(head, sizeof(head), "=== before boot#%u, %s, %s ===",
                 (unsigned)bootCount, _resetReasonStr(reason), at);
        crashLogAppend(head, tail, n);
    }
}

// ---------------------------------------------------------------------------
// M9/2.6 — Check for sensor pin conflicts with hardware config pins
// ---------------------------------------------------------------------------
static void _checkPinConflicts() {
    fs::FS* cfs = configFs();
    if (!cfs) return;
    File f = cfs->open("/platform_config.json", FILE_READ);
    if (!f) return;
    JsonDocument doc;
    if (deserializeJsonFile(doc, f) != DeserializationError::Ok) { f.close(); return; }
    f.close();

    JsonArray sensors = doc["sensors"].as<JsonArray>();
    if (sensors.isNull()) return;

    int flowPin = config.hardware.pinFlowSensor;
    for (JsonObject s : sensors) {
        if (!s["enabled"]) continue;
        int sPin = s["pin"] | -1;
        if (sPin >= 0 && sPin == flowPin) {
            DBGF("[WARN] M9: Sensor '%s' (type=%s) pin %d conflicts with "
                          "pinFlowSensor — dual ISR registration will panic!\n",
                          (const char*)(s["id"] | s["type"] | "?"),
                          (const char*)(s["type"] | "?"), flowPin);
        }
    }
}

// ---------------------------------------------------------------------------
// Register all sensor plugins and init pipeline (called in continuous/hybrid)
// ---------------------------------------------------------------------------
static void _initPlatform() {
    DBGLN("=== Platform v5.0: initialising sensors ===");

    // Register all plugins (guarded by setup.h toggles)
#ifdef SENSOR_BME280_ENABLED
    sensorManager.registerPlugin("bme280",  []()->ISensor*{ return new BME280Sensor(); });
    sensorManager.registerPlugin("bmp280",  []()->ISensor*{ return new BME280Sensor(); });
#endif
#ifdef FEATURE_REMOTE_NODES
    // Not wired to this board — values arrive via POST /api/ingest and are
    // drained on the normal sensor tick. See RemoteNodeSensor.h.
    sensorManager.registerPlugin("remote",  []()->ISensor*{ return new RemoteNodeSensor(); });
#endif
#ifdef SENSOR_BME688_ENABLED
    sensorManager.registerPlugin("bme688",  []()->ISensor*{ return new BME688Sensor("bme688"); });
    sensorManager.registerPlugin("bme680",  []()->ISensor*{ return new BME688Sensor("bme680"); });
#endif
#ifdef SENSOR_SDS011_ENABLED
    sensorManager.registerPlugin("sds011",  []()->ISensor*{ return new SDS011Sensor(); });
#endif
#ifdef SENSOR_PMS5003_ENABLED
    sensorManager.registerPlugin("pms5003", []()->ISensor*{ return new PMS5003Sensor(); });
#endif
#ifdef SENSOR_SPS30_ENABLED
    sensorManager.registerPlugin("sps30",   []()->ISensor*{ return new SPS30Sensor(); });
#endif
#ifdef SENSOR_ENS160_ENABLED
    sensorManager.registerPlugin("ens160",  []()->ISensor*{ return new ENS160Sensor(); });
#endif
#ifdef SENSOR_SGP30_ENABLED
    sensorManager.registerPlugin("sgp30",   []()->ISensor*{ return new SGP30Sensor(); });
#endif
#ifdef SENSOR_SCD4X_ENABLED
    sensorManager.registerPlugin("scd4x",   []()->ISensor*{ return new SCD4xSensor(); });
#endif
#ifdef SENSOR_VEML6075_ENABLED
    sensorManager.registerPlugin("veml6075",[]()->ISensor*{ return new VEML6075Sensor(); });
#endif
#ifdef SENSOR_VEML7700_ENABLED
    sensorManager.registerPlugin("veml7700",[]()->ISensor*{ return new VEML7700Sensor(); });
#endif
#ifdef SENSOR_BH1750_ENABLED
    sensorManager.registerPlugin("bh1750",  []()->ISensor*{ return new BH1750Sensor(); });
#endif
#ifdef SENSOR_WATERFLOW_ENABLED
    sensorManager.registerPlugin("yfs201",      []()->ISensor*{ return new WaterFlowSensor("yfs201",      450.0f); });
    sensorManager.registerPlugin("yfs403",      []()->ISensor*{ return new WaterFlowSensor("yfs403",      600.0f); });
    sensorManager.registerPlugin("water_flow",  []()->ISensor*{ return new WaterFlowSensor("water_flow",  0.0f);   });
#endif
#ifdef SENSOR_RAIN_ENABLED
    sensorManager.registerPlugin("rain",    []()->ISensor*{ return new RainSensor(); });
#endif
#ifdef SENSOR_WIND_ENABLED
    sensorManager.registerPlugin("wind",    []()->ISensor*{ return new WindSensor(); });
#endif
#ifdef SENSOR_SOIL_ENABLED
    sensorManager.registerPlugin("soil_moisture", []()->ISensor*{ return new SoilMoistureSensor(); });
#endif
#ifdef SENSOR_HCSR04_ENABLED
    sensorManager.registerPlugin("hcsr04", []()->ISensor*{ return new HCSR04Sensor(); });
#endif
#ifdef SENSOR_DS18B20_ENABLED
    sensorManager.registerPlugin("ds18b20", []()->ISensor*{ return new DS18B20Sensor(); });
#endif
#ifdef SENSOR_ZMPT101B_ENABLED
    sensorManager.registerPlugin("zmpt101b", []()->ISensor*{ return new ZMPT101BSensor(); });
#endif
#ifdef SENSOR_ZMCT103C_ENABLED
    sensorManager.registerPlugin("zmct103c", []()->ISensor*{ return new ZMCT103CSensor(); });
#endif

    // Load sensor configs from /platform_config.json
    if (configFs()) sensorManager.loadAndInit(*configFs());

    // Detect sensor pin conflicts with hardware flow sensor pin (M9)
    _checkPinConflicts();

    // Register exporters (guarded by setup.h toggles)
#ifdef EXPORT_MQTT_ENABLED
    g_mqttExporter = new MqttExporter();
    exportManager.addExporter(g_mqttExporter);
#endif
#ifdef EXPORT_HTTP_ENABLED
    exportManager.addExporter(new HttpExporter());
#endif
#ifdef EXPORT_SENSORCOMMUNITY_ENABLED
    exportManager.addExporter(new SensorCommunityExporter());
#endif
#ifdef EXPORT_OPENSENSEMAP_ENABLED
    exportManager.addExporter(new OpenSenseMapExporter());
#endif
#ifdef EXPORT_WEBHOOK_ENABLED
    exportManager.addExporter(new WebhookExporter());
#endif
    if (configFs()) exportManager.loadAndInit(*configFs());
    // Spool failed exports to LittleFS (always available, even without SD) (#4.7)
    if (littleFsAvailable) exportManager.setSpoolFS(&LittleFS);

    // Publish HA MQTT discovery payloads (runs after sensors and exporters are loaded)
#ifdef EXPORT_MQTT_ENABLED
    // Asked for here, published by ExportTask: a broker that does not answer
    // must not hold up the boot.
    if (g_mqttExporter) g_mqttExporter->requestHaDiscovery();
#endif

    // Initialise AlertEngine — loads /alerts.json from LittleFS if present
    if (configFs() && !alertEngine.begin(*configFs())) {
        Log.println("[Setup] WARNING: AlertEngine init failed — alerts disabled");
    }

    // Start FreeRTOS task pipeline.
    // R12 / AUDIT 2.1 + 1.6: bool return is now actually checked.  A failed
    // init() leaks nothing (cleanupPartialInit ran) but also leaves the
    // mutexes / queues NULL.  Trip safe mode so the web stack still starts
    // (PROGMEM failsafe + restart button) but ApiHandlers won't dispatch
    // mutating endpoints that would xSemaphoreTake(NULL) → assert.
    if (activeFS && !TaskManager::init(*activeFS)) {
        g_safeMode = true;
        Log.println("[SafeMode] TaskManager::init failed — entering safe mode "
                       "(sensor pipeline skipped)");
    }

    DBGF("Platform ready. Sensors: %d  Exporters: %d\n",
                  sensorManager.count(), exportManager.count());
}

// ============================================================================
// SETUP
// ============================================================================
void setup() {
    // ── Early GPIO snapshot (< 1ms) ──────────────────────────────────────────
    // Capture ALL GPIO states BEFORE any delays.
    // Reed switches are momentary; magnet may pass within 50–200 ms.
    //
    // R12 / AUDIT 1.1: pinMode each scanned pin to INPUT_PULLUP BEFORE
    // digitalRead so the bitmask reflects the wired signal, not the
    // floating-input garbage that previously poisoned earlyGPIO_bitmask
    // on cold boot. INPUT_PULLUP also matches the operating mode the
    // button / reed-switch handlers use later.
    //
    // R12 / AUDIT 1.2: GPIO 18-19 are USB D+/D- on the C3 SuperMini and
    // any C3 build with USB CDC on Boot. A plugged-in USB cable drives
    // those lines and skews the bitmask. Skip them under those builds;
    // GPIO 20-21 are still scanned (board exposes them as user IO).
    {
        earlyGPIO_bitmask = 0;
        for (uint8_t pin = 0; pin <= 10; pin++) {
            pinMode(pin, INPUT_PULLUP);
            if (digitalRead(pin)) earlyGPIO_bitmask |= (1UL << pin);
        }
        for (uint8_t pin = 18; pin <= 21; pin++) {
#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(ARDUINO_USB_CDC_ON_BOOT)
            if (pin == 18 || pin == 19) continue;   // USB D-/D+
#endif
            pinMode(pin, INPUT_PULLUP);
            if (digitalRead(pin)) earlyGPIO_bitmask |= (1UL << pin);
        }
        earlyGPIO_captured = true;
        earlyGPIO_millis   = millis();
    }

    Serial.begin(115200);
    // Before the first Log line: keeps the tail of the boot that just ended
    // (a crash's last words) and starts this boot's ring.
    logRingBegin();
    delay(100);

    // ── Restart circuit breaker (Pillar 3.7 / AUDIT FC.4) ─────────────────────
    // If we've seen ≥3 non-graceful resets without RESET_GUARD_HEALTHY_MS of uptime
    // between them, boot into SAFE_MODE: AP + web only, no sensor pipeline.
    {
        esp_reset_reason_t reason = esp_reset_reason();
        if (g_resetMagic != RESET_GUARD_MAGIC) {
            // Cold boot OR user-initiated restart (which invalidates magic
            // before ESP.restart() so this branch zeroes the counter on the
            // next boot regardless of reset reason).
            g_resetMagic         = RESET_GUARD_MAGIC;
            g_consecutiveResets  = 0;
        } else if (reason == ESP_RST_POWERON || reason == ESP_RST_DEEPSLEEP) {
            // Graceful boot/wake — clear counter so a future crash starts
            // the 3-reset window fresh.
            g_consecutiveResets  = 0;
        } else if (reason == ESP_RST_PANIC    || reason == ESP_RST_INT_WDT ||
                   reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT     ||
                   reason == ESP_RST_BROWNOUT || reason == ESP_RST_SW) {
            // Crash-style reset (software: requestFaultRestart()). Count it.
            g_consecutiveResets++;
        }
        // Anything else is neither: flashing over USB resets the C3 with a
        // reason this IDF reports as unknown, and is not a crash.
        if (g_consecutiveResets >= RESET_GUARD_MAX) {
            g_safeMode = true;
            s_safeModeFromCrashes = true;
            Log.printf("\n[SafeMode] %u consecutive resets — entering "
                          "AP-only safe mode (sensor pipeline skipped)\n",
                          (unsigned)g_consecutiveResets);
        }
    }

    DBGF("\n\n=== ESP32 Water Logger %s ===\n", getVersionString().c_str());
    DBGF("Early GPIO bitmask: 0x%08X\n", earlyGPIO_bitmask);

    loadConfig();
    applyTimeZone();   // local time from here on, NTP or not

    initStorage();
    // The data log's sensor columns, before anything writes a row.
    datalogColsBegin(LittleFS);

    // R12 / AUDIT 1.7: with formatOnFail=false, a corrupt LittleFS leaves
    // littleFsAvailable=false. Trip safe mode so we boot AP-only with the
    // PROGMEM failsafe UI (no LittleFS-backed assets needed) and the user
    // can decide to wipe the partition via the explicit "Format" button.
    if (!littleFsAvailable) {
        g_safeMode = true;
        Log.println("[SafeMode] LittleFS mount failed — entering safe mode "
                       "(use failsafe UI to format if needed)");
    }

    // R11: load board profile from /board_profile.txt (nullptr → first-run
    // wizard required; FirstRunGate in WebServer.cpp redirects all non-
    // wizard routes to /firstrun while g_setupRequired is true).
    g_boardProfile  = BoardProfiles::load();
    g_setupRequired = (g_boardProfile == nullptr);
    Log.printf("[BoardProfile] %s\n",
                  g_boardProfile ? g_boardProfile->name
                                 : "none — first-run wizard required");

    // Pass 5 phase 2: register IModule adapters for WiFi/OTA/theme and
    // hydrate them from /config/modules.json.  config.bin still wins when
    // the file is missing (first boot); saveConfig() will seed it on the
    // next save_* so subsequent boots read from JSON.
    moduleRegistry.add(&WiFiModule::instance());
    moduleRegistry.add(&OtaModule::instance());
    moduleRegistry.add(&ThemeModule::instance());
    moduleRegistry.add(&DataLogModule::instance());
    moduleRegistry.add(&TimeModule::instance());
    // USB-CDC preference module. begin() (with its interactive first-run setup)
    // isn't called in the headless runtime, so refresh the cached NVS value
    // before loadAll/saveAll seed the modules.json shadow from it.
    usbCdc.syncFromNvs();
    moduleRegistry.add(&UsbCdcConfigModule::instance());
#ifdef MODULE_HEATER_ENABLED
    // Registered before loadAll() so its saved pin/setpoints are hydrated from
    // modules.json.  It stays disabled until the user enables it and assigns a
    // pin; ProcessingTask drives the control loop from there.
    moduleRegistry.add(&HeaterModule::instance());
#endif
#ifdef MODULE_FORECAST_ENABLED
    moduleRegistry.add(&forecastModule);
#endif
    // modules.json lives on LittleFS, next to config.bin: saveConfig() always
    // writes it there. Loading it from activeFS meant that with an SD card as
    // storage every boot read a defaults-only copy on the card, and settings
    // kept only in modules.json (the forecast coordinates) were lost.
    if (littleFsAvailable) {
        moduleRegistry.loadAll(LittleFS);
        if (!LittleFS.exists(ModuleRegistry::DEFAULT_PATH)) {
            moduleRegistry.saveAll(LittleFS);  // seed from current DeviceConfig
        }
    }
    moduleRegistry.startAll();  // AUDIT 6.11: complete IModule lifecycle post-load

    int expectedActive = (config.hardware.wakeupMode == WAKEUP_GPIO_ACTIVE_HIGH) ? HIGH : LOW;

    // ── Measure button hold duration ─────────────────────────────────────────
    if (earlyGPIO_captured) {
        bool ffStill = (digitalRead(config.hardware.pinWakeupFF) == expectedActive);
        bool pfStill = (digitalRead(config.hardware.pinWakeupPF) == expectedActive);
        if (ffStill || pfStill) {
            unsigned long holdStart = earlyGPIO_millis;
            while (millis() - holdStart < 5000) {
                ffStill = (digitalRead(config.hardware.pinWakeupFF) == expectedActive);
                pfStill = (digitalRead(config.hardware.pinWakeupPF) == expectedActive);
                if (!ffStill && !pfStill) break;
                delay(10);
            }
            buttonHeldMs = millis() - holdStart;
        } else {
            buttonHeldMs = 0;
        }
        DBGF("Button held: %lums\n", buttonHeldMs);
    }

    initHardware();   // Configure pin modes AND initialize RTC BEFORE reading time

    // ── Wake timestamp ────────────────────────────────────────────────────────
    // Unguarded on purpose: this runs before TaskManager::init() creates
    // rtcMutex, and nothing else exists yet to share the bus with.
    if (Rtc) {
        RtcDateTime now = Rtc->GetDateTime();
        currentWakeTimestamp = now.IsValid() ? now.Unix32Time() : 0;
    }

    if (bootcount_restore) { restoreBootCount(); bootcount_restore = false; }
    bootCount++;
    backupBootCount();
    DBGF("Boot count: %d\n", bootCount);

    // ── Watchdog recovery log ─────────────────────────────────────────────────
    // The rename first, so an older build's history carries over rather than
    // being orphaned under a name nothing reads any more.
    eventLogMigrate();
    _writeResetLog();

    // ── OTA rollback support ─────────────────────────────────────────────────
    OtaManager::boot();

    // ── Wake reason ───────────────────────────────────────────────────────────
    // R14 / AUDIT 6.3: wakeUpButtonStr is now char[16]; copy from the
    // String returned by getWakeupReason() with strlcpy null-terminate.
    {
        String reason = getWakeupReason();
        strlcpy(wakeUpButtonStr, reason.c_str(), sizeof(wakeUpButtonStr));
    }
    DBGF("Wake reason: %s\n", wakeUpButtonStr);

    int  wifiTrigState  = digitalRead(config.hardware.pinWifiTrigger);

    apModeTriggered = (wifiTrigState == expectedActive) ||
                      (strcmp(wakeUpButtonStr, "WIFI") == 0)       ||
                      config.forceWebServer;

    onlineLoggerMode = config.forceWebServer &&
                       (wifiTrigState != expectedActive) &&
                       (strcmp(wakeUpButtonStr, "WIFI") != 0);

    // Safe-mode override: force AP + web, ignore client mode + online mode.
    if (g_safeMode) {
        apModeTriggered          = true;
        onlineLoggerMode         = false;
        g_forceApMode            = true;
    }

    // First-run override: when no board profile is selected the device has no
    // valid pins (every DefaultPins entry is PIN_UNSET) and cannot do useful
    // logging — the user MUST complete the wizard first. Without this the
    // legacy path below sees apModeTriggered=false (wifi-trigger pin is unset,
    // forceWebServer defaults to false) and the loop() STATE_IDLE branch deep-
    // sleeps after ~2 s, so the AP + /firstrun wizard never comes up and the
    // device appears dead. Force AP + web exactly like safe-mode so the wizard
    // is reachable. (FirstRunGate in WebServer.cpp then redirects all non-
    // wizard routes to /firstrun while g_setupRequired is true.)
    if (g_setupRequired) {
        apModeTriggered          = true;
        onlineLoggerMode         = false;
        g_forceApMode            = true;
    }

    // ── WiFi + Web Server ─────────────────────────────────────────────────────
    g_platformMode = _detectPlatformMode();

    // Set sleep guard: continuous keeps FreeRTOS tasks alive → no legacy deep sleep
    // Hybrid also blocks legacy 2-second sleep; its own timed sleep runs in loop()
    g_sleepMode = (g_platformMode != PLATFORM_LEGACY) ? 2 : 0;

    // Load per-mode sleep tuning from platform_config.json
    _loadSleepConfig();

    // In hybrid/continuous mode the web server (and WiFi) always starts — no button press required.
    // Exception: hybrid timer wake keeps its headless sensor cycle so WiFi doesn't delay readings.
    // If wifiMode=CLIENT and connection fails, the existing fallback below starts AP mode.
    if (g_platformMode != PLATFORM_LEGACY && !apModeTriggered) {
        bool isHybridTimerWake = (g_platformMode == PLATFORM_HYBRID && strcmp(wakeUpButtonStr, "TIMER") == 0);
        if (!isHybridTimerWake) {
            apModeTriggered = true;
            DBGLN("Non-legacy: auto-activating web server");
        }
    }

    if (apModeTriggered) {
        DBGLN(onlineLoggerMode ? "=== Online Logger ===" : "=== Web Server ===");
        setCpuFrequencyMhz(cpuActiveMhzFor(config.hardware.activeCpuMHz));

        if (!onlineLoggerMode) flushLogBufferToFS();

        if (!g_forceApMode && config.network.wifiMode == WIFIMODE_CLIENT) {
            if (!connectToWiFi()) { wifiFallbackToAP = true; startAPMode(); }
        } else {
            startAPMode();
        }

        setupWebServer();   // <- WebServer.cpp

        // Auto NTP sync on boot when WiFi client is connected (no RTC needed)
        if (wifiConnectedAsClient && !rtcValid) {
            bool ok = syncTimeFromNTP();
            if (ok) rtcValid = true;
            g_lastNtpSyncResult = ok ? 1 : -1;
            DBGF("Auto NTP: %s\n", ok ? "OK" : "FAIL");
        }

        // Platform v5.0: start sensor pipeline in continuous/hybrid mode.
        // SAFE_MODE (Pillar 3.7) forces the legacy-style minimal-mutex branch
        // so we have a working web server but ZERO sensor / exporter tasks
        // — the goal is OTA recovery, not data collection.
        if (!g_safeMode && g_platformMode != PLATFORM_LEGACY) {
            // Allocate the web ring buffer before the pipeline starts — this is
            // the only path that ever pushes to it (ProcessingTask). Legacy and
            // safe mode start no tasks, so the ring would stay permanently
            // empty there; allocating anyway would reserve megabytes of PSRAM
            // and construct every slot on each safe-mode boot for nothing.
            // Until this runs every RingBuffer accessor is a documented no-op,
            // so an early /api/sensors request is served as an empty ring.
            webRingBufInit();
            #ifdef FEATURE_KINDLE_DASHBOARD
            // Before _initPlatform(), which starts ProcessingTask: an untracked
            // series silently drops every reading that arrives before track() is
            // called, and route registration is far enough downstream to lose a
            // visible slice of the first hour.
            kindleTrackTrends(true);
            // AFTER the track()s, never before: the snapshot fills the series
            // this build decided to keep, and finds nothing to fill if they do
            // not exist yet. See TrendStore.h.
            trendStoreLoad();
            #endif
            _initPlatform();
        } else {
            // Legacy OR safe-mode: no sensor pipeline, no FreeRTOS tasks.
            // BUT the shared mutexes must still exist so that API handlers
            // (e.g. /api/readings, /api/latest) can safely take/give them
            // instead of asserting on a NULL handle at queue.c:1545.
            // TaskManager::init() is intentionally NOT called here — it would
            // start SensorTask/StorageTask/etc. which are meaningless without
            // a valid platform_config.json.
            webDataMutex = xSemaphoreCreateMutex();
            configMutex  = xSemaphoreCreateMutex();
            wireMutex    = xSemaphoreCreateMutex();
            fsMutex      = xSemaphoreCreateMutex();
            if (!webDataMutex || !configMutex || !wireMutex || !fsMutex) {
                Log.println("[Setup] WARNING: mutex creation failed");
            }
            // Skip AlertEngine in safe-mode (minimises surface).
            if (!g_safeMode && configFs() && !alertEngine.begin(*configFs())) {
                Log.println("[Setup] WARNING: AlertEngine init failed — alerts disabled");
            }
        }

        // Register all API routes once here — after moduleRegistry.add() (so
        // the per-module /api/modules/:id detail/enable/restart routes are
        // created with count() > 0) and after both setup paths above. Both the
        // continuous (_initPlatform) and legacy/safe branches reach this point,
        // so a single registration covers every mode without duplicating
        // handlers on the AsyncWebServer.
        registerApiRoutes(server);
#ifdef FEATURE_KINDLE_DASHBOARD
        // Registered before startWebServer() with everything else: adding a
        // route after server.begin() corrupts the handler list.
        registerKindleDashboard(server);
#endif

        // Start the AsyncTCP listener now that EVERY route is registered.
        // server.begin() must run AFTER setupWebServer() + registerApiRoutes();
        // adding routes after begin() corrupts the handler list and produces
        // null-deref crashes on the first incoming request.
        startWebServer();

        if (onlineLoggerMode) {
            // Skip Arduino attachInterrupt when platform mode is active:
            // WaterFlowSensor::init() already registers the ISR via
            // gpio_isr_handler_add(); dual registration causes a panic (#6).
            // Also skip when the flow pin is unset (first-run wizard not yet
            // completed) — attachInterrupt on an invalid GPIO can abort.
            if (g_platformMode == PLATFORM_LEGACY &&
                config.hardware.pinFlowSensor != PIN_UNSET) {
                attachInterrupt(digitalPinToInterrupt(config.hardware.pinFlowSensor),
                                onFlowPulse, FALLING);
            }
            configureWakeup();
        }
    } else {
        DBGLN("=== Normal Logging Mode ===");
        setCpuFrequencyMhz(config.hardware.cpuFreqMHz);
        // Guard: skip Arduino ISR when WaterFlowSensor is handling the pin (#6)
        // or when the flow pin is unset (first-run wizard not yet completed).
        if (g_platformMode == PLATFORM_LEGACY &&
            config.hardware.pinFlowSensor != PIN_UNSET) {
            attachInterrupt(digitalPinToInterrupt(config.hardware.pinFlowSensor),
                            onFlowPulse, FALLING);
        }

        // Platform v5.0: start sensor pipeline on normal boot when configured
        // for continuous or hybrid mode (no web server routes needed here).
        // Skip in safe-mode per Pillar 3.7.
        if (!g_safeMode && g_platformMode != PLATFORM_LEGACY) {
#ifdef FEATURE_KINDLE_DASHBOARD
            // Same reason as the web-mode path above: track before the task
            // that feeds the ring exists. track() is idempotent, so a boot
            // that reaches both call sites costs nothing — and so is the load,
            // which merges the same bytes into the same series.
            kindleTrackTrends(true);
            trendStoreLoad();
#endif
            _initPlatform();
        }
    }

    // ── Hybrid timer wakeup: quick headless sensor cycle → back to sleep ─────
    // When the hybrid periodic timer fires, skip the full web/flow cycle:
    // just let sensor tasks run for g_hybridActiveMs, flush data, then re-sleep.
    if (g_platformMode == PLATFORM_HYBRID && !apModeTriggered && strcmp(wakeUpButtonStr, "TIMER") == 0) {
        DBGF("[Hybrid] Timer wake: sensor window %ums...\n", g_hybridActiveMs);
        // H2: non-blocking active window — poll in 100ms steps so shouldRestart is honoured
        uint32_t windowEnd = millis() + g_hybridActiveMs;
        while (millis() < windowEnd) {
            if (shouldRestart) {
                datalogFlushAndWait(3000);   // the rows not written yet
#ifdef FEATURE_KINDLE_DASHBOARD
                // The hour in progress, before the power goes — see the sleep
                // path below and the restart path in loop().
                trendStoreSave();
#endif
                // Invalidate magic so the next boot's setup() takes the
                // cold-boot branch and zeroes the counter regardless of
                // ESP_RST_SW. Setting g_consecutiveResets=0 alone is
                // insufficient — setup() would increment it on the SW reset.
                if (!g_restartIsFault) {
                    OtaManager::confirmHealthyStop("restart");
                    g_resetMagic = 0;
                }
                _logRestart();
                safeWiFiShutdown();
                delay(100);
                ESP.restart();
            }
            delay(100);
        }
        flushLogBufferToFS();
#ifdef FEATURE_KINDLE_DASHBOARD
        // RAM DOES NOT SURVIVE DEEP SLEEP, so the hour in progress goes with
        // it unless it is written first. trendStoreTick() only writes when an
        // hour rolls, which is right for a device left running and useless
        // here — and on this path loop() is never entered at all, so the tick
        // never runs: the chart was restored from flash at every wake and
        // never advanced past whatever the last restart happened to write.
        trendStoreSave();
#endif
        configureWakeup();            // re-arm GPIO wakeup sources
        esp_sleep_enable_timer_wakeup((uint64_t)g_hybridSleepMs * 1000ULL);
        TaskManager::shutdown();
        DBGF("[Hybrid] Timer cycle done — sleeping %us\n", g_hybridSleepMs / 1000);
        Serial.flush();
        OtaManager::confirmHealthyStop("sleep");
        esp_deep_sleep_start();
        // unreachable — execution resumes from setup() after wakeup
    }

    // ── Continuous mode: init activity clock ─────────────────────────────────
    if (g_platformMode == PLATFORM_CONTINUOUS) {
        g_contLastActivity = millis();
        // Enable WiFi modem sleep from the start if configured
        if (modemSleepAllowed()) WiFi.setSleep(true);
    }

    // ── Init logging cycle ────────────────────────────────────────────────────
    lastLoggingCycleStartTime = millis();
    cycleStartTime  = millis();
    stateStartTime  = millis();
    lastFlowPulseTime = 0;
    strlcpy(cycleStartedBy,
            wakeUpButtonStr[0] != '\0' ? wakeUpButtonStr : "BOOT",
            sizeof(cycleStartedBy));

    int currentFFState = digitalRead(config.hardware.pinWakeupFF);
    int currentPFState = digitalRead(config.hardware.pinWakeupPF);
    stableFFState    = currentFFState;
    stablePFState    = currentPFState;
    lastFFButtonState = currentFFState;
    lastPFButtonState = currentPFState;
    lastFFDebounceTime = millis();
    lastPFDebounceTime = millis();

    // In platform mode (>=1), WaterFlowSensor owns the flow ISR; the legacy
    // flow state machine has no pulse source and must stay in STATE_IDLE.
    if (g_platformMode != PLATFORM_LEGACY) {
        loggingState = STATE_IDLE;
    } else if (strcmp(wakeUpButtonStr, "FF_BTN") == 0) {
        cycleButtonSet = true; strlcpy(cycleStartedBy, "FF_BTN", sizeof(cycleStartedBy));
        loggingState   = STATE_WAIT_FLOW;
    } else if (strcmp(wakeUpButtonStr, "PF_BTN") == 0) {
        cycleButtonSet = true; strlcpy(cycleStartedBy, "PF_BTN", sizeof(cycleStartedBy));
        loggingState   = STATE_WAIT_FLOW;
    } else if (onlineLoggerMode) {
        if (currentFFState == expectedActive) {
            strlcpy(cycleStartedBy, "FF_BTN", sizeof(cycleStartedBy)); cycleButtonSet = true;
            loggingState   = STATE_WAIT_FLOW;
        } else if (currentPFState == expectedActive) {
            strlcpy(cycleStartedBy, "PF_BTN", sizeof(cycleStartedBy)); cycleButtonSet = true;
            loggingState   = STATE_WAIT_FLOW;
        } else {
            loggingState = STATE_IDLE;
        }
    } else {
        loggingState = STATE_IDLE;
    }

    DBGLN("Setup complete!");

    // Phase 3 — start survival telemetry and (chaos build only) fault injection.
    // No-ops in a normal build; active only under [env:chaos_simulator].
    CHAOS_TELEMETRY_BEGIN();
    CHAOS_MONKEY_BEGIN();
}

// ============================================================================
// LOOP
// ============================================================================
void loop() {
    // Phase 3 — emit a structured @TLM telemetry snapshot (rate-limited inside).
    // No-op in a normal build.
    CHAOS_TELEMETRY_TICK();

    // ── OTA rollback watchdog ────────────────────────────────────────────────
    // No-op once the running image is confirmed; while pending, confirms
    // automatically after OTA_CONFIRM_TIMEOUT_MS (default 90 s) of stable
    // operation.  A panic or hardware-watchdog reset before then triggers
    // a bootloader-level rollback to the previous slot.
    OtaManager::tick(millis());

    // Low heap and lost readings go to the event log, with what was running.
    heapWatchTick(millis());

    // ── Restart circuit breaker — clear counter after healthy uptime ──────────
    // This long without a watchdog/panic = this image runs cleanly.  Reset the
    // counter so the NEXT crash starts the 3-reset window from scratch.
    // (Pillar 3.7 / AUDIT FC.4)
    {
        static bool s_resetCounterCleared = false;
        if (!s_resetCounterCleared && millis() > RESET_GUARD_HEALTHY_MS) {
            g_consecutiveResets   = 0;
            s_resetCounterCleared = true;
        }
    }

    // ── Out of safe mode by itself ────────────────────────────────────────────
    // Only when a run of crashes put it there (not a filesystem that does not
    // mount), and only with nobody connected who may be repairing it.
    if (s_safeModeFromCrashes && !shouldRestart) {
        static uint32_t s_safeIdleSince = 0;
        if (WiFi.softAPgetStationNum() > 0) s_safeIdleSince = millis();
        if (millis() - s_safeIdleSince >= SAFE_MODE_RETRY_MS) {
            requestRestart("leaving safe mode");
            restartTimer = millis();
        }
    }

    // ── Back from the fallback access point to the configured network ─────────
    tickWifiFallback(millis());

    // ── Serial WiFi provisioner (deploy.py [W] option) ────────────────────────
    // Non-blocking except during active wifi_scan (~2 s) and wifi_connect (≤20 s).
    // Listens for {"cmd":"..."} JSON lines; replies prefixed with >>SP<<.
    serialProvisioner.tick();
    // ── Captive-portal DNS pump (no-op when AP mode is off) ───────────────────
    // The DNS responder is non-blocking; we just need to drain the queue once
    // per loop iteration so phones get prompt replies and the OS-level portal
    // banner triggers within a second of joining the AP.
    tickCaptivePortalDNS();

    // ── Deferred NTP sync ─────────────────────────────────────────────────────
    // The /sync_time web handler sets g_pendingNtpSync=1 and returns 202 so it
    // doesn't block the AsyncTCP worker. We run the actual sync (up to ~10 s)
    // here on the main task, where blocking is fine.
    if (g_pendingNtpSync == 1) {
        g_pendingNtpSync = 2;  // running
        bool ok = syncTimeFromNTP();
        if (ok) rtcValid = true;
        g_lastNtpSyncResult = ok ? 1 : -1;
        g_pendingNtpSync    = 0;
    }

    // Auto-retry NTP while we lack a valid clock. The boot sync fires only
    // once; if it failed (DNS not ready, SNTP slow within its window) there was
    // previously no further attempt until the user pressed /sync_time. Re-queue
    // periodically as long as we're a connected client without valid time, so
    // the clock self-heals. Stops as soon as a sync succeeds (rtcValid = true).
    {
        static uint32_t s_lastNtpRetry = 0;
        const uint32_t NTP_RETRY_INTERVAL_MS = 60000;  // 1 min between attempts
        // wifiConnectedAsClient is sticky, so confirm the live link too —
        // otherwise a bare STA drop would keep enqueuing syncs.
        bool clientLinkUp = wifiConnectedAsClient && WiFi.status() == WL_CONNECTED;
        if (clientLinkUp && !rtcValid && g_pendingNtpSync == 0) {
            uint32_t nowMs = millis();
            if (s_lastNtpRetry == 0) {
                s_lastNtpRetry = nowMs;  // start the timer; first retry after the interval
            } else if (nowMs - s_lastNtpRetry >= NTP_RETRY_INTERVAL_MS) {
                s_lastNtpRetry = nowMs;
                g_pendingNtpSync = 1;    // handled by the block above next iteration
            }
        } else if (!clientLinkUp || rtcValid) {
            // Reset on disconnect (or once time is valid) so a reconnect gets a
            // fresh stabilization window instead of firing a blocking sync the
            // instant the link returns, before DNS/IP are ready.
            s_lastNtpRetry = 0;
        }
    }

    // ── ESP-NOW battery nodes ────────────────────────────────────────────────
    // Started lazily rather than from setup(), for two reasons. ESP-NOW rides
    // the station interface and inherits its channel, so bringing it up before
    // the association has settled means adding peers to a radio that has not
    // chosen a channel yet. And every boot path — web mode, continuous, hybrid
    // — reaches loop(), so one site here covers what would otherwise be four.
    //
    // The tick drains what the receive callback parked. It must run on this
    // task and not that one: it walks the ingest mailbox and may write flash,
    // and the WiFi task is no place for either.
#ifdef FEATURE_ESPNOW_INGEST
    {
        static bool     s_espnowUp      = false;
        static uint32_t s_espnowRetryAt = 0;
        if (!s_espnowUp && WiFi.status() == WL_CONNECTED &&
            (int32_t)(millis() - s_espnowRetryAt) >= 0) {
            s_espnowUp = espnowIngestBegin();
            if (!s_espnowUp) s_espnowRetryAt = millis() + 5000;
        }
        if (s_espnowUp) espnowIngestTick();
    }
#endif

#ifdef FEATURE_REMOTE_NODES
    // ── Node configuration (docs/NODE_CONFIG.md) ─────────────────────────────
    // UDP discovery replies (§3.1) and the network handover's automatic switch
    // (§4). Here, before the mode-specific early returns below, for the same
    // reason as the ESP-NOW tick above.
    nodeCfgApiTick();
#endif

#ifdef FEATURE_KINDLE_DASHBOARD
    // ── The 24-hour chart, written down when an hour finishes ────────────────
    // A flag test on every pass and a ~1.7 KB write about twenty-four times a
    // day. Here and not in ProcessingTask because that one is the path every
    // reading takes, and a filesystem write in it would stall the pipeline for
    // as long as the flash felt like taking.
    trendStoreTick();
#endif

    // ── SSE live heartbeat (1 Hz) ─────────────────────────────────────────────
    // No-op when no EventSource clients are subscribed.
    //
    // This is the one place the main task touches an async client. It is safe
    // because the pinned web server locks its client list against the AsyncTCP
    // task that mutates it — see the note above publishLiveEvent() in
    // WebServer.cpp, and the dependency note in platformio.ini. Do not add a
    // second such caller.
    {
        static uint32_t s_lastLiveTick = 0;
        uint32_t now = millis();
        if (now - s_lastLiveTick >= 1000) {
            s_lastLiveTick = now;
            publishLiveEvent();
        }
    }

    // ── Deferred WiFi shutdown (R13 3.15) ────────────────────────────────────
    if (g_pendingWiFiShutdown) {
        g_pendingWiFiShutdown = false;
        safeWiFiShutdown();
    }

    // ── Deferred RTC hardware write (AUDIT 3.17) ─────────────────────────────
    // /set_time updates the POSIX clock immediately and stores the time
    // components here.  The actual DS1302 register writes (3 × delay) run from
    // loop() where blocking is acceptable.
    if (g_pendingRtcSet.load(std::memory_order_acquire) && Rtc) {
        // Copy struct BEFORE clearing the flag so a concurrent /set_time can't
        // write g_pendingRtcTime between the flag-clear and the struct-read.
        // (Codex review: clear-then-read leaves a race window.)
        PendingRtcSet t = g_pendingRtcTime;
        g_pendingRtcSet.store(false, std::memory_order_relaxed);
        // ~120 ms of bus time. Under rtcMutex so a pipeline task's clock read
        // cannot land in the middle of the write and address a register this
        // sequence never meant to touch.
        MutexGuard rg(rtcMutex, pdMS_TO_TICKS(1000));
        if (rtcMutex && !rg.isLocked()) {
            Log.println("[RTC] hardware clock not written: bus busy, will retry");
            g_pendingRtcSet.store(true, std::memory_order_release);
        } else {
            Rtc->SetIsWriteProtected(false); delay(10);
            Rtc->SetIsRunning(true);         delay(10);
            RtcDateTime dt(t.year, t.month, t.day, t.hour, t.minute, 0);
            Rtc->SetDateTime(dt);            delay(100);
            Rtc->SetIsWriteProtected(true);
        }
    }

    // ── Deferred OTA rollback (AUDIT 3.16) ───────────────────────────────────
    // /api/ota/rollback sets this flag after sending its 200 response so the
    // AsyncTCP worker is never blocked by delay() waiting for transmission.
    if (g_pendingOtaRollback.load(std::memory_order_acquire)) {
        g_pendingOtaRollback.store(false, std::memory_order_relaxed);
        OtaManager::rollback();
        // rollback() normally resets the device; if it returns, trigger the
        // normal restart path so the device doesn't hang.
        requestRestart("ota rollback");
        restartTimer  = millis();
    }

    // ── Restart check ─────────────────────────────────────────────────────────
    // ПОПРАВКА: използваме safeWiFiShutdown() преди ESP.restart()
    // Това изчиства WiFi radio state и предотвратява "phantom WiFi pin" проблема:
    // при следващ boot earlyGPIO snapshot НЕ вижда стар HIGH на WiFi pin.
    if (shouldRestart && millis() - restartTimer > 2000) {
        DBGLN("Restarting...");
        Serial.flush();

        // The data log's rows still in RAM — the legacy buffer and
        // StorageTask's batch — before the power goes.
        datalogFlushAndWait(3000);

#ifdef FEATURE_KINDLE_DASHBOARD
        // THE HOUR IN PROGRESS, before the power goes. trendStoreTick() only
        // writes when an hour has rolled, which is right for a device left
        // alone and wrong for one about to restart: whatever has been measured
        // since the last roll would go with it, and a reader who pressed
        // Restart would come back to a chart with a bite out of the right-hand
        // end. It is one flash write on a path that is already about to spend
        // two seconds and a radio shutdown.
        trendStoreSave();
#endif

        // A restart somebody asked for (a settings save, the button) shows the
        // new image works: keep it, or the bootloader would go back to the old
        // one now. A restart by the software watchdog shows the opposite, so
        // it leaves the image unconfirmed, and it counts towards safe mode.
        //
        // For every other restart the magic is cleared, so the next boot
        // zeroes the counter although the reset reason is ESP_RST_SW: three
        // quick presses of Restart must not end in safe mode.
        if (!g_restartIsFault) {
            OtaManager::confirmHealthyStop("restart");
            g_resetMagic = 0;
        }
        _logRestart();
        safeWiFiShutdown();   // ← КЛЮЧОВО: изчиства WiFi преди рестарт
        delay(100);
        ESP.restart();
    }

    // ── Continuous platform mode ──────────────────────────────────────────────
    // FreeRTOS tasks handle all sensing; loop() only manages idle power.
    // C3: buttons remain functional — debounce + publish events through pipeline.
    if (g_platformMode == PLATFORM_CONTINUOUS) {
        _manageContinuousPower();

        // C3: poll buttons in continuous mode
        debounceButton(config.hardware.pinWakeupFF, lastFFButtonState, stableFFState,
                       lastFFDebounceTime, highCountFF);
        debounceButton(config.hardware.pinWakeupPF, lastPFButtonState, stablePFState,
                       lastPFDebounceTime, highCountPF);

        if (highCountFF > 0 || highCountPF > 0) {
            // Publish button event as SensorReading through the pipeline
            // The pipeline's clock, like every other producer: ProcessingTask
            // judges this reading's timestamp against the system clock, so
            // stamping it from the DS1302 is how a button press ends up
            // classified as backfill. See pipelineNowEpoch() in TaskManager.h.
            const uint32_t ts = pipelineNowEpoch();

            if (highCountFF > 0) {
                SensorReading btn = SensorReading::make(ts, "buttons", "gpio",
                    "ff_press", (float)highCountFF, "count", QUALITY_GOOD);
                if (sensorQueue) xQueueSend(sensorQueue, &btn, 0);
                highCountFF = 0;
            }
            if (highCountPF > 0) {
                SensorReading btn = SensorReading::make(ts, "buttons", "gpio",
                    "pf_press", (float)highCountPF, "count", QUALITY_GOOD);
                if (sensorQueue) xQueueSend(sensorQueue, &btn, 0);
                highCountPF = 0;
            }
            // Reset idle timer — user is active
            g_contLastActivity = millis();
            g_lastWebActivity  = millis();
        }

        // C4: software watchdog
        // Stamp restartTimer only on the rising edge. Re-stamping every
        // iteration (this runs ~every 10ms) keeps millis()-restartTimer pinned
        // below the 2000ms graceful-reboot threshold, so the reboot never fires
        // and the device floods "[Watchdog] Task N stuck" forever instead of
        // recovering.
        char why[48];
        if (!TaskManager::checkHealth(why, sizeof(why)) && !shouldRestart) {
            requestFaultRestart(why); restartTimer = millis();
        }
        delay(10);
        return;
    }

    // Pure Web Server mode (legacy or hybrid with web server active)
    if (apModeTriggered && !onlineLoggerMode) {
        // Hybrid: still manage power if idle
        if (g_platformMode == PLATFORM_HYBRID) _manageContinuousPower();
        // C4: software watchdog in hybrid/web mode — rising-edge only so the
        // 2000ms graceful-reboot window can actually elapse (see note above).
        char why[48];
        if (g_platformMode != PLATFORM_LEGACY && !TaskManager::checkHealth(why, sizeof(why)) && !shouldRestart) {
            requestFaultRestart(why); restartTimer = millis();
        }
        delay(10);
        // Hybrid must fall through to the idle-sleep check at the bottom of loop().
        if (g_platformMode != PLATFORM_HYBRID) return;
    }

    // ── Button debounce ───────────────────────────────────────────────────────
    debounceButton(config.hardware.pinWakeupFF, lastFFButtonState, stableFFState,
                   lastFFDebounceTime, highCountFF);
    debounceButton(config.hardware.pinWakeupPF, lastPFButtonState, stablePFState,
                   lastPFDebounceTime, highCountPF);

    // Track flow
    if (flowSensorPulseDetected) {
        flowSensorPulseDetected = false;
        lastFlowPulseTime = millis();
    }

    // Test mode LED
    if (config.flowMeter.testMode) {
        static bool pinConfigured = false;
        if (!pinConfigured) { pinMode(config.hardware.pinWifiTrigger, OUTPUT); pinConfigured = true; }
        if (pulseCount.load(std::memory_order_relaxed) > 0 && lastFlowPulseTime > 0) {
            if      (millis() - lastFlowPulseTime < 100 && config.flowMeter.blinkDuration > 0) digitalWrite(config.hardware.pinWifiTrigger, (millis() / config.flowMeter.blinkDuration) % 2);
            else if (millis() - lastFlowPulseTime < TEST_MODE_HOLD_MS) digitalWrite(config.hardware.pinWifiTrigger, HIGH);
            else    digitalWrite(config.hardware.pinWifiTrigger, LOW);
        } else {
            digitalWrite(config.hardware.pinWifiTrigger, LOW);
        }
    }

    // ── State machine ─────────────────────────────────────────────────────────
    switch (loggingState) {

        case STATE_IDLE:
            if (g_platformMode == PLATFORM_LEGACY && highCountFF > 0) {
                strlcpy(cycleStartedBy, "FF_BTN", sizeof(cycleStartedBy)); cycleButtonSet = true;
                loggingState   = STATE_WAIT_FLOW;
                stateStartTime = millis(); cycleStartTime = millis();
                if (onlineLoggerMode && Rtc) {
                    MutexGuard rg(rtcMutex, pdMS_TO_TICKS(200));
                    RtcDateTime now = (rtcMutex && !rg.isLocked())
                                      ? RtcDateTime(0, 0, 0, 0, 0, 0)
                                      : Rtc->GetDateTime();
                    currentWakeTimestamp = now.IsValid() ? now.Unix32Time() : 0;
                }
                highCountFF = 0; highCountPF = 0;
            } else if (g_platformMode == PLATFORM_LEGACY && highCountPF > 0) {
                strlcpy(cycleStartedBy, "PF_BTN", sizeof(cycleStartedBy)); cycleButtonSet = true;
                loggingState   = STATE_WAIT_FLOW;
                stateStartTime = millis(); cycleStartTime = millis();
                if (onlineLoggerMode && Rtc) {
                    MutexGuard rg(rtcMutex, pdMS_TO_TICKS(200));
                    RtcDateTime now = (rtcMutex && !rg.isLocked())
                                      ? RtcDateTime(0, 0, 0, 0, 0, 0)
                                      : Rtc->GetDateTime();
                    currentWakeTimestamp = now.IsValid() ? now.Unix32Time() : 0;
                }
                highCountFF = 0; highCountPF = 0;
            } else if (!onlineLoggerMode && g_sleepMode < 2 && !apModeTriggered && millis() - stateStartTime >= 2000) {
                DBGLN("No button -> sleep");
                configureWakeup();
                Serial.flush();
                _doSleep();
            }
            break;

        case STATE_WAIT_FLOW:
            if (pulseCount.load(std::memory_order_relaxed) > 0) {
                loggingState   = STATE_MONITORING;
                stateStartTime = millis();
            } else if (millis() - stateStartTime >= BUTTON_WAIT_FLOW_MS) {
                loggingState = STATE_DONE;
            }
            break;

        case STATE_MONITORING:
            if (millis() - lastFlowPulseTime >= FLOW_IDLE_TIMEOUT_MS) {
                loggingState = STATE_DONE;
            }
            break;

        case STATE_DONE: {
            // R28 / AUDIT 6.4: exchange(0) is the atomic read-clear; the
            // previous noInterrupts/interrupts pair around volatile uint32_t
            // is no longer needed since pulseCount is std::atomic<uint32_t>.
            uint32_t currentPulses = pulseCount.exchange(0, std::memory_order_relaxed);

            bool hasActivity = (currentPulses > 0 || highCountFF > 0 || highCountPF > 0);

            if (hasActivity) {
                // Post-correction (safe division)
                float ppl = config.flowMeter.pulsesPerLiter;
                if (ppl < 1.0f || !isfinite(ppl)) ppl = 450.0f;
                float cal = config.flowMeter.calibrationMultiplier;
                if (cal <= 0.0f || !isfinite(cal)) cal = 1.0f;
                float corrVol = (float)currentPulses / ppl * cal;
                bool extendedHold = (config.datalog.manualPressThresholdMs > 0) &&
                                    (buttonHeldMs >= config.datalog.manualPressThresholdMs);

                if (config.datalog.postCorrectionEnabled &&
                    highCountFF == 0 && highCountPF == 0 &&
                    corrVol > 0 && !extendedHold) {
                    // R14 / AUDIT 6.3: copy the original BEFORE mutating
                    // cycleStartedBy below — a const char* into the
                    // global buffer would otherwise observe the new value.
                    char orig[16];
                    strlcpy(orig, cycleStartedBy, sizeof(orig));
                    bool corrected = false;
                    if (strcmp(cycleStartedBy, "PF_BTN") == 0 && corrVol >= config.datalog.pfToFfThreshold) {
                        strlcpy(cycleStartedBy, "FF_BTN", sizeof(cycleStartedBy));
                        if (!onlineLoggerMode) strlcpy(wakeUpButtonStr, "FF_BTN", sizeof(wakeUpButtonStr));
                        corrected = true;
                    } else if (strcmp(cycleStartedBy, "FF_BTN") == 0 && corrVol <= config.datalog.ffToPfThreshold) {
                        strlcpy(cycleStartedBy, "PF_BTN", sizeof(cycleStartedBy));
                        if (!onlineLoggerMode) strlcpy(wakeUpButtonStr, "PF_BTN", sizeof(wakeUpButtonStr));
                        corrected = true;
                    }
                    if (corrected && fsAvailable && activeFS) {
                        char btnLogPath[80];
                        size_t flen = strlen(config.datalog.folder);
                        if (flen == 0 || (flen == 1 && config.datalog.folder[0] == '/')) {
                            snprintf(btnLogPath, sizeof(btnLogPath), "/btn_log.txt");
                        } else {
                            const char* slash = (config.datalog.folder[flen - 1] == '/') ? "" : "/";
                            const char* lead  = (config.datalog.folder[0] == '/') ? "" : "/";
                            snprintf(btnLogPath, sizeof(btnLogPath), "%s%s%sbtn_log.txt", lead, config.datalog.folder, slash);
                        }
                        File btnLog = activeFS->open(btnLogPath, FILE_APPEND);
                        if (btnLog) {
                            int exp = (config.hardware.wakeupMode == WAKEUP_GPIO_ACTIVE_HIGH) ? HIGH : LOW;
                            bool ffSnap   = earlyGPIO_captured && config.hardware.pinWakeupFF < 32   && ((exp==HIGH)==(bool)((earlyGPIO_bitmask>>config.hardware.pinWakeupFF)&1));
                            bool pfSnap   = earlyGPIO_captured && config.hardware.pinWakeupPF < 32   && ((exp==HIGH)==(bool)((earlyGPIO_bitmask>>config.hardware.pinWakeupPF)&1));
                            bool wifiSnap = earlyGPIO_captured && config.hardware.pinWifiTrigger < 32 && ((exp==HIGH)==(bool)((earlyGPIO_bitmask>>config.hardware.pinWifiTrigger)&1));
                            char line[160];
                            snprintf(line, sizeof(line),
                                "#:%d|bitmask:0x%08lX|early:FF=%d,PF=%d,WIFI=%d|held:%lums|CORR:%s->%s|L:%.2f",
                                bootCount, earlyGPIO_bitmask,
                                ffSnap, pfSnap, wifiSnap,
                                buttonHeldMs, orig, cycleStartedBy, corrVol);
                            btnLog.println(line);
                            btnLog.close();
                        }
                    }
                }

                addLogEntry(currentPulses);   // L2: pass captured pulses
                flushLogBufferToFS();
            }

            if (onlineLoggerMode) {
                noInterrupts(); cycleTotalPulses += currentPulses; interrupts();  // L2: already cleared above
                highCountFF = 0; highCountPF = 0;
                strlcpy(cycleStartedBy, "IDLE", sizeof(cycleStartedBy)); cycleButtonSet = false;
                loggingState   = STATE_IDLE;
                stateStartTime = millis(); cycleStartTime = millis();
                lastFlowPulseTime = 0;
            } else if (!shouldRestart && !onlineLoggerMode && g_sleepMode < 2) {
                configureWakeup();
                DBGLN("Going to sleep...");
                Serial.flush();
                _doSleep();
            } else if (!shouldRestart && !onlineLoggerMode && g_platformMode == PLATFORM_HYBRID) {
                // Hybrid: after a flow cycle, reset idle timer so hybrid sleep
                // won't fire immediately — give sensors time to log the event.
                g_hybridIdleStart = millis();
            }
            break;
        }
    }

    // ── Hybrid mode: deep sleep after extended idle ───────────────────────────
    // g_sleepMode == 2 blocks the legacy 2-second sleep above.
    // Instead, wait g_hybridIdleMs in STATE_IDLE before sleeping with both
    // a GPIO wakeup (buttons/flow) and a periodic timer for sensor reads.
    if (g_platformMode == PLATFORM_HYBRID && !onlineLoggerMode && !shouldRestart) {
        // H4: also allow sleep when web server is active but no clients connected
        bool webIdle = apModeTriggered ? (WiFi.softAPgetStationNum() == 0) : true;
        if (loggingState == STATE_IDLE && webIdle) {
            if (g_hybridIdleStart == 0) g_hybridIdleStart = millis();

            if (millis() - g_hybridIdleStart >= g_hybridIdleMs) {
                flushLogBufferToFS();
                configureWakeup(); // GPIO: buttons + flow pin
                esp_sleep_enable_timer_wakeup((uint64_t)g_hybridSleepMs * 1000ULL);
                DBGF("[Hybrid] Idle %us → deep sleep %us (GPIO+timer)\n",
                              g_hybridIdleMs / 1000, g_hybridSleepMs / 1000);
                // H3: clean WiFi before sleep if it was started
                if (wifiConnectedAsClient || apModeTriggered) safeWiFiShutdown();
                _doSleep();
            }
        } else {
            // Active cycle in progress or clients connected — reset idle timer
            g_hybridIdleStart = 0;
        }
    }
}
