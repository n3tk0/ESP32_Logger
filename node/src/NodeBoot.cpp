#include "NodeBoot.h"

#include <user_interface.h>

#include "NodeSync.h"

// In 4-byte blocks of the RTC user memory. eboot's update command lives in the
// first 32 (128 bytes): writing there would lose a staged firmware image.
static const uint32_t kRtcBlock = 64;
static const uint32_t kHealthyMs = 10UL * 60UL * 1000UL;

static NodeSync::CrashGuard s_guard;
static bool s_healthy = false;

static void save() {
    ESP.rtcUserMemoryWrite(kRtcBlock, reinterpret_cast<uint32_t*>(&s_guard), sizeof(s_guard));
}

bool nodeBootBegin() {
    ESP.rtcUserMemoryRead(kRtcBlock, reinterpret_cast<uint32_t*>(&s_guard), sizeof(s_guard));
    const uint32_t why = ESP.getResetInfoPtr()->reason;
    const bool safe = s_guard.boot(why == REASON_DEFAULT_RST || why == REASON_EXT_SYS_RST);
    save();
    return safe;
}

void nodeBootTick() {
    if (s_healthy || millis() < kHealthyMs) return;
    s_healthy = true;
    s_guard.healthy();
    save();
}

void nodeRestart() {
    s_guard.leaving();
    save();
    ESP.restart();
}

void nodeRestartWithSensors() {
    s_guard.retrying();
    save();
    ESP.restart();
}
