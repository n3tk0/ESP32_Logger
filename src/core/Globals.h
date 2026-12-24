#pragma once

#include "Config.h"
#include <Arduino.h>
// Header-bloat audit: <FS.h> stays (fs::FS is referenced by many consumers of
// this central header), but the heavy concrete FS backends <LittleFS.h> and
// <SD.h> are not needed here — only the `extern fs::FS* activeFS` pointer and
// bool availability flags are declared.  Files that touch the LittleFS / SD
// global objects include those headers directly.
#include <FS.h>
#include <atomic>
#include "../drivers/DS1302_Mini.h"
#include <ESPAsyncWebServer.h>

// ============================================================================
// GLOBAL OBJECTS
// ============================================================================
extern DeviceConfig config;
extern ThreeWire*   rtcWire;
extern RtcDS1302<ThreeWire>* Rtc;
extern AsyncWebServer server;

// ============================================================================
// STORAGE STATE
// ============================================================================
extern fs::FS* activeFS;
extern bool    sdAvailable;
extern bool    littleFsAvailable;
extern bool    fsAvailable;
// Fixed char arrays, not String: these are written from setup/loop and read
// by AsyncTCP workers, the same cross-task reason as wakeUpButtonStr below.
extern char    currentStorageView[16];   // "internal" | "sdcard"

// ============================================================================
// WIFI / NETWORK STATE
// ============================================================================
extern bool   apModeTriggered;
extern bool   wifiConnectedAsClient;
extern bool   wifiFallbackToAP;
extern bool   onlineLoggerMode;
extern char   connectedSSID[33];      // 32 + NUL, the 802.11 maximum

// ============================================================================
// LOGGING BUFFER (RTC_DATA_ATTR survives deep sleep)
// ============================================================================
extern RTC_DATA_ATTR LogEntry logBuffer[LOG_BATCH_SIZE];
extern RTC_DATA_ATTR int      logBufferCount;
extern RTC_DATA_ATTR int      bootCount;
extern RTC_DATA_ATTR bool     bootcount_restore;

// ============================================================================
// WAKE / CYCLE STATE
// ============================================================================
extern uint32_t currentWakeTimestamp;
// R14 / AUDIT 6.3: char[] instead of String. These are mutated from
// loop() and read by AsyncTCP workers — a String buffer pointer
// triple is not safe across that cross-task boundary. Fixed char
// arrays mean reads see at-worst a partially-updated byte sequence,
// not a freed pointer. Writers use strncpy + explicit null-terminate;
// readers compare with strcmp.
extern char     wakeUpButtonStr[16];
extern char     cycleStartedBy[16];
extern bool     cycleButtonSet;
extern unsigned long cycleStartTime;
extern volatile uint32_t cycleTotalPulses;

// Early GPIO snapshot
extern uint32_t      earlyGPIO_bitmask;
extern bool          earlyGPIO_captured;
extern unsigned long earlyGPIO_millis;
extern unsigned long buttonHeldMs;

// ============================================================================
// BUTTON DEBOUNCE STATE
// ============================================================================
extern int           highCountFF;
extern int           highCountPF;
extern int           stableFFState, stablePFState;
extern unsigned long lastFFDebounceTime, lastPFDebounceTime;
extern int           lastFFButtonState, lastPFButtonState;

// ============================================================================
// ISR STATE
// ============================================================================
// R28 / AUDIT 2.13 + 6.4: std::atomic<uint32_t> — flow ISR increments racing
// loop()/web reads. fetch_add(relaxed) on RISC-V emits an aligned word add;
// exchange(0) in loop() replaces the noInterrupts/interrupts read-clear pair.
extern std::atomic<uint32_t> pulseCount;
// R12 / AUDIT 1.5: lastFFInterrupt / lastPFInterrupt / ffPressed / pfPressed
// removed with the dead onFFButton / onPFButton ISRs (HardwareManager.cpp).
extern volatile unsigned long lastFlowInterrupt;
extern volatile bool          flowSensorPulseDetected;

// ============================================================================
// STATE MACHINE
// ============================================================================
extern LoggingState  loggingState;
extern unsigned long stateStartTime;
extern unsigned long lastFlowPulseTime;

// ============================================================================
// SYSTEM FLAGS
// ============================================================================
extern bool          rtcValid;
extern bool          shouldRestart;
/// Why the pending restart was asked for, written to the event log just before
/// it happens. The first request wins; a char array for the same cross-task
/// reason as the arrays above.
extern char          g_restartCause[48];
/// shouldRestart = true, with the cause for the event log.
void requestRestart(const char* cause);
// The same for the software watchdog: the restart counts as a crash (safe
// mode after RESET_GUARD_MAX in a row) and does not confirm a new firmware.
void requestFaultRestart(const char* cause);
extern bool          g_restartIsFault;
extern unsigned long restartTimer;

// ============================================================================
// PLATFORM MODE
// ============================================================================
// Detected at boot from /platform_config.json.  Owned in Globals.cpp; the
// sketch initialises it from _detectPlatformMode() during setup().  Other
// translation units (TaskManager, StorageTask, FlowRunLogger) read it to
// pick the appropriate storage / flow-logging path.
extern PlatformMode g_platformMode;

// ============================================================================
// BOARD PROFILE (R11 — pin-rules registry, AUDIT 5.x / 23.1 / 31.x family)
// ----------------------------------------------------------------------------
// Loaded once at boot from /board_profile.txt.  nullptr means no profile
// is selected — the first-run wizard must run before pin assignments can
// be validated. See src/core/BoardProfiles.h for the validator API.
// ============================================================================
struct BoardProfile;
extern const BoardProfile* g_boardProfile;

// True if the first-run wizard must complete before normal operation.
// Set during setup() if g_boardProfile == nullptr; cleared when the user
// successfully POSTs /api/firstrun. While true, the web server redirects
// all non-wizard routes to /firstrun.
extern bool g_setupRequired;

// ============================================================================
// PLATFORM SLEEP CONTROL
// ============================================================================
// 0 = deep sleep allowed (legacy default)
// 1 = light/modem sleep only
// 2 = no sleep (continuous, web server active)
extern uint8_t g_sleepMode;

// ============================================================================
// MISC
// ============================================================================
extern unsigned long lastLoggingCycleStartTime;

// Web activity timestamp — updated by web request handlers (C2 power restore)
extern volatile uint32_t g_lastWebActivity;

// ============================================================================
// DEFERRED ACTIONS (executed from loop() so async handlers don't block)
// ============================================================================
// (<atomic> is included at the top of this header.)
// g_pendingNtpSync:      0 = idle, 1 = requested, 2 = running
// g_lastNtpSyncResult:   0 = unknown, 1 = ok, -1 = fail
extern volatile uint8_t g_pendingNtpSync;
extern volatile int8_t  g_lastNtpSyncResult;

// g_pendingWiFiShutdown: set by async handlers that need safeWiFiShutdown();
//                        loop() calls it so AsyncTCP worker is never blocked.
extern volatile bool g_pendingWiFiShutdown;

// g_pendingOtaRollback / g_pendingRtcSet: std::atomic<bool> so writer (AsyncTCP
// task) and reader (main loop, potentially on a different core) see consistent
// state without relying on volatile alone.  release-store pairs with
// acquire-load so any data written before the flag (g_pendingRtcTime struct)
// is visible to the reader.  (AUDIT 3.16 / 3.17)
extern std::atomic<bool> g_pendingOtaRollback;

// g_pendingRtcSet: /set_time updates the POSIX clock immediately (non-blocking)
// then sets this flag so loop() performs the hardware RTC writes (3 × delay)
// without blocking the AsyncTCP worker.  (AUDIT 3.17)
struct PendingRtcSet {
    uint16_t year;
    uint8_t  month, day, hour, minute;
};
extern std::atomic<bool> g_pendingRtcSet;
extern PendingRtcSet     g_pendingRtcTime;  // written before release-store above

// ============================================================================
// RESTART CIRCUIT BREAKER (Pillar 3.7 / AUDIT FC.4)
// ----------------------------------------------------------------------------
// Counts consecutive non-graceful resets in RTC memory: panics, hardware
// watchdogs, brownouts and restarts by the software watchdog. If 3+ happen
// without RESET_GUARD_HEALTHY_MS of uptime in between, setup() enters
// SAFE_MODE: skips _initPlatform / legacy state-machine, brings up WiFi AP
// + web server only, so the user can OTA-recover.
//
// RESET_GUARD_MAGIC distinguishes a real warm boot (magic preserved) from a
// cold boot where RTC slow memory contents are undefined.
// ============================================================================
constexpr uint32_t RESET_GUARD_MAGIC = 0x57415445;  // "WATE"

constexpr uint32_t RESET_GUARD_MAX = 3;
// Longer than the software watchdog needs to notice a stuck task (60 s of
// grace and 30 s of silence, TaskManager::checkHealth): at 60 s the count was
// cleared before that watchdog could ever fire.
constexpr uint32_t RESET_GUARD_HEALTHY_MS = 180000;
// Safe mode has no exports, no logging and no client WiFi. With nobody on its
// access point for this long, a normal start is tried again.
constexpr uint32_t SAFE_MODE_RETRY_MS = 30UL * 60000UL;

extern uint32_t g_resetMagic;
extern uint32_t g_consecutiveResets;
// Safe mode and the first-run wizard run as an access point whatever the
// network settings say. A flag, not config.network.wifiMode: any save made
// from there wrote that change into the settings.
extern bool     g_forceApMode;
extern bool                    g_safeMode;
