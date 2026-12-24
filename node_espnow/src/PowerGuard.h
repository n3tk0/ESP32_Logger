// ============================================================================
// node_espnow/src/PowerGuard.h — when a battery node should not even try
//
// A cell near the end does not fail cleanly. The radio's burst pulls it under
// the brownout threshold, the chip resets, starts at once, transmits, and
// resets again: a node that lasted months empties what is left in an hour, and
// takes a lithium cell well below the voltage it can be recharged from. A
// firmware that crashes at every start does the same with the supply healthy.
//
// So, on a battery only: under CUTOFF_MV the node sleeps an hour without
// measuring or transmitting and looks again; after a brownout, or CRASHES
// crashes in a row, it sleeps the same hour before its next try.
//
// Host-testable: no Arduino, no IDF.
// ============================================================================
#pragma once

#include <stdint.h>

namespace enpower {

static const uint16_t CUTOFF_MV = 3200;
/// Below this it is not the cell that was measured: the regulator would not be
/// running the chip. A pin with no divider on it floats at anything, and must
/// not put a healthy node to sleep for good.
static const uint16_t IMPLAUSIBLE_MV = 2500;
static const uint16_t SLEEP_S   = 3600;
static const uint8_t  CRASHES   = 3;

enum class Start : uint8_t { Normal, Brownout, Crash };

enum class Verdict : uint8_t { Go, SleepBrownout, SleepCrashes };

/// At boot. `crashes` lives in RTC memory and counts crashed starts since the
/// last completed wake. It is left one short of the limit, so each hour buys
/// one try and not three.
static inline Verdict onStart(Start why, uint8_t& crashes, bool battery) {
    if (why == Start::Crash && crashes < 0xFF) crashes++;
    if (!battery) return Verdict::Go;
    if (why == Start::Brownout) return Verdict::SleepBrownout;
    if (why == Start::Crash && crashes >= CRASHES) {
        crashes = CRASHES - 1;
        return Verdict::SleepCrashes;
    }
    return Verdict::Go;
}

/// `mv` 0 = no divider fitted, or not a battery's voltage: never a reason.
static inline bool tooLow(uint16_t mv, bool battery) {
    return battery && mv >= IMPLAUSIBLE_MV && mv < CUTOFF_MV;
}

}  // namespace enpower
