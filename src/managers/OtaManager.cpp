#include "OtaManager.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
#include "../core/Globals.h"
#include "../core/EventLog.h"       // eventLogPrintf
#include "../setup.h"               // OTA_CONFIRM_TIMEOUT_MS
#include "../pipeline/DataPipeline.h"
#include "../utils/MutexGuard.h"
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <LittleFS.h>

// OTA_CONFIRM_TIMEOUT_MS is configured in setup.h (default 90 s).
// It controls how long the new firmware must run without crashing before
// the watchdog flips the OTA app slot to "valid".  Until then a panic or
// hardware-watchdog reset triggers a bootloader rollback to the previous
// slot on next boot.

// The Arduino core confirms every image before setup() runs, unless this says
// it will be done later: initArduino() calls it, and its own weak version
// returns false. Without it the state here was never PENDING_VERIFY and
// nothing below did anything: a firmware that crashed at boot stayed.
extern "C" bool verifyRollbackLater() { return true; }

static bool s_pending       = false;
static bool s_confirmed     = false;
static bool s_rollbackCapable = false;   // true only if bootloader supports rollback
static uint32_t s_pendingDeadline = 0;   // millis() when watchdog auto-confirms

// Configurable auto-confirm policy (set by OtaModule::load from modules.json).
// Defaults preserve the historical behavior (compile-time window, auto-confirm).
static uint32_t s_autoConfirmMs        = (uint32_t)OTA_CONFIRM_TIMEOUT_MS;
static bool     s_requireManualConfirm = false;

// Cache partition labels so they survive the lifetime of the program
static char s_runningLabel[8]  = "";
static char s_previousLabel[8] = "";

// ---------------------------------------------------------------------------
// Through eventLogPrintf() rather than opening the file here.
//
// This used to write to LittleFS by name while /api/diag read the same log
// from activeFS — so on a board configured for an SD card, every OTA event was
// written where nothing ever looked. The helper resolves the filesystem once,
// the same way for every writer.
static void _logOtaEvent(const char* event) {
    eventLogPrintf("boot#%u  OTA_%s  running=%s",
                   (unsigned)bootCount, event, s_runningLabel);
}

// ---------------------------------------------------------------------------
void OtaManager::boot() {
    // Cache running partition label
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running && running->label) {
        strncpy(s_runningLabel, running->label, sizeof(s_runningLabel) - 1);
    }

    // Cache previous (rollback target) partition label
    const esp_partition_t* prev = esp_ota_get_last_invalid_partition();
    if (!prev) {
        // No invalid partition — try next OTA slot as previous
        const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
        if (next && next->label) {
            strncpy(s_previousLabel, next->label, sizeof(s_previousLabel) - 1);
        }
    } else if (prev->label) {
        strncpy(s_previousLabel, prev->label, sizeof(s_previousLabel) - 1);
    }

    // Check if current firmware needs verification.
    // If the bootloader was NOT built with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    // (the core's own 2.0.x ones and tools/bootloader are), the state will always be
    // ESP_OTA_IMG_VALID or ESP_OTA_IMG_UNDEFINED — rollback-on-crash is inactive
    // but manual rollback via rollback() still works.
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK) {
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            s_pending          = true;
            s_rollbackCapable  = true;
            s_pendingDeadline  = millis() + s_autoConfirmMs;
            if (s_requireManualConfirm) {
                Log.printf("[OTA] Firmware pending verify on %s — manual confirm required "
                              "(POST /api/ota/confirm)\n", s_runningLabel);
            } else {
                Log.printf("[OTA] Firmware pending verify on %s — confirming in %us\n",
                              s_runningLabel, (unsigned)(s_autoConfirmMs / 1000));
            }
            _logOtaEvent("PENDING_VERIFY");
        } else if (state == ESP_OTA_IMG_VALID) {
            s_confirmed = true;
            DBGF("[OTA] Firmware on %s already confirmed\n", s_runningLabel);
        } else {
            // ESP_OTA_IMG_UNDEFINED / ESP_OTA_IMG_NEW etc.
            s_confirmed = true;  // no rollback-capable bootloader, treat as valid
            DBGF("[OTA] Partition state %d — rollback-on-crash unavailable\n", state);
        }
    } else {
        // Single app partition or esp_ota API unavailable
        s_confirmed = true;
        DBGF("[OTA] Partition state query failed — rollback disabled\n");
    }

    // Note: we deliberately do NOT auto-confirm here.  Confirming inside
    // setup() means the slot is marked valid before the device has run
    // long enough to demonstrate stability — a firmware that crashes 30 s
    // after boot would never get rolled back.  tick() handles confirmation
    // once OTA_CONFIRM_TIMEOUT_MS has actually elapsed.
}

// ---------------------------------------------------------------------------
void OtaManager::tick(uint32_t nowMs) {
    if (s_confirmed || !s_pending) return;
    // Safe mode runs none of what a new image has to prove. It stays pending,
    // so the next restart brings the previous firmware back.
    if (g_safeMode) return;
    // Manual-confirm mode: never auto-confirm. The image stays pending until
    // an explicit /api/ota/confirm, or rolls back on the next crash.
    if (s_requireManualConfirm) return;
    // millis() wraps at ~49.7 days; using signed difference makes the
    // comparison wrap-safe (positive ⇒ deadline still in the future,
    // ≤ 0 ⇒ deadline reached/passed).
    int32_t remaining = (int32_t)(s_pendingDeadline - nowMs);
    if (remaining <= 0) {
        Log.printf("[OTA] Stability window elapsed (%us) — confirming\n",
                      (unsigned)(s_autoConfirmMs / 1000));
        confirm();
    }
}

// ---------------------------------------------------------------------------
uint32_t OtaManager::millisUntilConfirm() {
    if (s_confirmed || !s_pending) return 0;
    if (s_requireManualConfirm) return 0;   // no countdown — awaiting manual confirm
    int32_t remaining = (int32_t)(s_pendingDeadline - millis());
    return (remaining > 0) ? (uint32_t)remaining : 0;
}

// ---------------------------------------------------------------------------
void OtaManager::setConfirmPolicy(uint32_t autoConfirmMs, bool requireManual) {
    if (autoConfirmMs > 0) s_autoConfirmMs = autoConfirmMs;
    s_requireManualConfirm = requireManual;

    // RE-ARM THE DEADLINE when one is already running. At boot the order is in
    // this setting's favour — the sketch calls moduleRegistry.loadAll(), and
    // so OtaModule::load() and this function, before OtaManager::boot()
    // computes the deadline — so the configured window is already the one in
    // force there. This is for the other caller: POST /api/modules/ota while
    // an image is pending verify, where leaving the old deadline in place
    // would ignore the change on the one boot it was made for.
    //
    // Measured from now rather than from boot: the window is "survive this
    // long", and the part already survived is not what the setting is about.
    if (s_pending && !s_confirmed) {
        s_pendingDeadline = millis() + s_autoConfirmMs;
    }
}

uint32_t OtaManager::autoConfirmMs()        { return s_autoConfirmMs; }
bool     OtaManager::requireManualConfirm() { return s_requireManualConfirm; }

// ---------------------------------------------------------------------------
bool OtaManager::confirm() {
    if (s_confirmed) return true;

    // After an upload the active otadata entry is the NEW image's, and the
    // call below marks whatever is active: it would confirm a firmware that
    // has not run yet. The running one was confirmed when the upload began.
    const esp_partition_t* run  = esp_ota_get_running_partition();
    const esp_partition_t* boot = esp_ota_get_boot_partition();
    if (run && boot && run->address != boot->address) return false;

    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        s_confirmed       = true;
        s_pending         = false;
        s_pendingDeadline = 0;
        Log.printf("[OTA] Firmware confirmed on %s\n", s_runningLabel);
        _logOtaEvent("CONFIRMED");
        return true;
    }

    Log.printf("[OTA] Confirm failed: %s\n", esp_err_to_name(err));
    return false;
}

// ---------------------------------------------------------------------------
void OtaManager::confirmHealthyStop(const char* what) {
    if (s_confirmed || !s_pending) return;
    if (g_safeMode || (s_requireManualConfirm && strcmp(what, "sleep") != 0)) {
        _logOtaEvent("NOT_CONFIRMED");   // the previous firmware boots next
        return;
    }
    Log.printf("[OTA] confirming before %s\n", what);
    confirm();
}

// ---------------------------------------------------------------------------
bool OtaManager::rollback() {
    // Verify a previous partition exists before attempting rollback
    const esp_partition_t* prev = esp_ota_get_next_update_partition(nullptr);
    if (!prev) {
        Log.println("[OTA] Rollback impossible — no alternate partition");
        return false;
    }

    Log.printf("[OTA] Rolling back from %s to %s\n",
                  s_runningLabel, s_previousLabel);
    _logOtaEvent("ROLLBACK");

    // A ROLLBACK IS A DECISION, NOT A CRASH. It reboots through
    // esp_ota_mark_app_invalid_rollback_and_reboot(), which the next boot sees
    // as ESP_RST_SW with the reset-guard magic still valid — so the safe-mode
    // circuit breaker counted it as a crash-style reset. Three rollbacks
    // inside a minute each (a bad image being rejected repeatedly is exactly
    // when that happens) dropped the device into AP-only safe mode on top of
    // the rollback it was already doing. Every other deliberate restart path
    // in the firmware zeroes the magic for this reason; this one did not.
    g_resetMagic = 0;

    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    // If we get here, rollback failed (reboot didn't happen)
    Log.printf("[OTA] Rollback failed: %s\n", esp_err_to_name(err));
    return false;
}

// ---------------------------------------------------------------------------
bool OtaManager::isPendingVerify() {
    return s_pending && !s_confirmed;
}

// ---------------------------------------------------------------------------
const char* OtaManager::runningPartitionLabel() {
    return s_runningLabel;
}

// ---------------------------------------------------------------------------
const char* OtaManager::previousPartitionLabel() {
    return s_previousLabel;
}

bool OtaManager::isRollbackCapable() {
    return s_rollbackCapable;
}
