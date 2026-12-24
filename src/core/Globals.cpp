#include "Globals.h"

// ============================================================================
// GLOBAL OBJECTS
// ============================================================================
DeviceConfig config;
ThreeWire*   rtcWire = nullptr;
RtcDS1302<ThreeWire>* Rtc = nullptr;
AsyncWebServer server(80);

// ============================================================================
// STORAGE STATE
// ============================================================================
fs::FS* activeFS          = nullptr;
bool    sdAvailable       = false;
bool    littleFsAvailable = false;
bool    fsAvailable       = false;
char    currentStorageView[16] = "internal";

// ============================================================================
// WIFI / NETWORK STATE
// ============================================================================
bool   apModeTriggered      = false;
bool   wifiConnectedAsClient = false;
bool   wifiFallbackToAP     = false;
bool   onlineLoggerMode     = false;
char   connectedSSID[33]     = "";

// ============================================================================
// LOGGING BUFFER
// ============================================================================
RTC_DATA_ATTR LogEntry logBuffer[LOG_BATCH_SIZE];
RTC_DATA_ATTR int      logBufferCount   = 0;
RTC_DATA_ATTR int      bootCount        = 0;
RTC_DATA_ATTR bool     bootcount_restore = true;

// ============================================================================
// WAKE / CYCLE STATE
// ============================================================================
uint32_t     currentWakeTimestamp = 0;
char         wakeUpButtonStr[16]  = "";
char         cycleStartedBy[16]   = "BOOT";
bool         cycleButtonSet       = false;
unsigned long cycleStartTime      = 0;
volatile uint32_t cycleTotalPulses = 0;

uint32_t      earlyGPIO_bitmask = 0;
bool          earlyGPIO_captured = false;
unsigned long earlyGPIO_millis  = 0;
unsigned long buttonHeldMs      = 0;

// ============================================================================
// BUTTON DEBOUNCE STATE
// ============================================================================
int           highCountFF      = 0;
int           highCountPF      = 0;
int           stableFFState    = LOW;
int           stablePFState    = LOW;
unsigned long lastFFDebounceTime = 0;
unsigned long lastPFDebounceTime = 0;
int           lastFFButtonState = LOW;
int           lastPFButtonState = LOW;

// ============================================================================
// ISR STATE
// ============================================================================
std::atomic<uint32_t> pulseCount{0};
// R12 / AUDIT 1.5: lastFFInterrupt / lastPFInterrupt / ffPressed / pfPressed
// were touched only by the dead onFFButton / onPFButton ISRs (now deleted).
// Removed alongside their ISRs.
volatile unsigned long lastFlowInterrupt    = 0;
volatile bool         flowSensorPulseDetected = false;
// R28 / AUDIT 6.6: isrDebounceUs removed — write-only sibling of the deleted
// onFFButton/onPFButton ISRs.  Flow ISR uses the compile-time constant
// ISR_DEBOUNCE_MICROS directly.

// ============================================================================
// STATE MACHINE
// ============================================================================
LoggingState  loggingState    = STATE_IDLE;
unsigned long stateStartTime  = 0;
unsigned long lastFlowPulseTime = 0;

// ============================================================================
// SYSTEM FLAGS
// ============================================================================
bool          rtcValid      = false;
bool          shouldRestart = false;
char          g_restartCause[48] = "";

bool          g_restartIsFault = false;

void requestFaultRestart(const char* cause) {
    if (!shouldRestart) g_restartIsFault = true;
    requestRestart(cause);
}

void requestRestart(const char* cause) {
    if (!shouldRestart) strlcpy(g_restartCause, cause ? cause : "", sizeof(g_restartCause));
    shouldRestart = true;
}
unsigned long restartTimer  = 0;

// ============================================================================
// MISC
// ============================================================================
unsigned long lastLoggingCycleStartTime = 0;

// ============================================================================
// PLATFORM MODE — initialised in Logger.ino setup() via _detectPlatformMode().
// ============================================================================
PlatformMode g_platformMode = PLATFORM_LEGACY;

// ============================================================================
// BOARD PROFILE — populated by BoardProfiles::load() in setup() after
// initStorage().  nullptr until the first-run wizard saves a selection.
// ============================================================================
const BoardProfile* g_boardProfile = nullptr;
bool                g_setupRequired = false;

// ============================================================================
// PLATFORM SLEEP CONTROL
// ============================================================================
uint8_t g_sleepMode = 0;

// Web activity timestamp (C2 power restore)
volatile uint32_t g_lastWebActivity = 0;

// Deferred NTP sync — driven from loop() so /sync_time never blocks AsyncTCP
volatile uint8_t g_pendingNtpSync    = 0;
volatile int8_t  g_lastNtpSyncResult = 0;
volatile bool    g_pendingWiFiShutdown = false;
std::atomic<bool> g_pendingOtaRollback{false};
std::atomic<bool> g_pendingRtcSet{false};
PendingRtcSet     g_pendingRtcTime = {};

// ============================================================================
// Restart circuit breaker — state persists across software resets, NOT power.
// See Globals.h header block for protocol. (Pillar 3.7 / AUDIT FC.4)
// ============================================================================
// RTC_NOINIT, not RTC_DATA: the bootloader loads .rtc.data from flash again on
// every reset except a wake from deep sleep, so as RTC_DATA both were 0 after
// each crash, the count never passed 0 and safe mode never started.
RTC_NOINIT_ATTR uint32_t g_resetMagic;
RTC_NOINIT_ATTR uint32_t g_consecutiveResets;
bool                    g_forceApMode       = false;
bool                    g_safeMode          = false;
