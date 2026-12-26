#pragma once
// ============================================================================
// src/alerts/AlertCond.h
//
// One condition of an alert rule, and the short history that a condition on a
// change needs. Nothing here knows about tasks, files or the web, so
// tests/host/test_alert_engine.cpp drives it as AlertEngine does.
//
// A condition compares either the reading itself ("humidity above 70") or how
// far it has moved within a window ("pressure down by 3.6 over 3 h"), or how
// long its sensor has been silent ("no data for 30 min").
//
// THE MOVE IS MEASURED FROM THE HIGHEST (OR LOWEST) POINT IN THE WINDOW, not
// from its far end. The pressure jumps up by a few hPa as a storm's gust front
// passes, and the fall before it must still count then. It also makes a window
// that is not full yet safe after a restart: it can only find a smaller move
// than there was, never one that did not happen.
// ============================================================================
#include <math.h>
#include <stdint.h>
#include <string.h>

constexpr int      ALERT_MAX_CONDS    = 3;
constexpr uint32_t ALERT_SLOT_S       = 300;      ///< history step: five-minute means
constexpr int      ALERT_SLOTS        = 37;       ///< three hours back, and the slot being filled
constexpr uint32_t ALERT_MAX_WINDOW_S = (ALERT_SLOTS - 1) * ALERT_SLOT_S;

/// A condition whose sensor has been quiet for this long no longer holds: an
/// alert says what is so now. Longer than the hour a node with a low battery
/// sleeps between readings; a sensor set to report less often than that gets
/// two of its own intervals (AlertCond::holds).
constexpr int32_t  ALERT_STALE_S      = 5400;

enum AlertOp : uint8_t { AOP_NEVER, AOP_GT, AOP_LT, AOP_GE, AOP_LE, AOP_EQ, AOP_DROP, AOP_RISE,
                         AOP_QUIET };

constexpr const char* ALERT_OP_NAMES[] = { "", ">", "<", ">=", "<=", "==", "drop", "rise", "quiet" };

/// An operator nobody knows stays a condition that never holds.
inline AlertOp alertOpParse(const char* s) {
    for (int i = AOP_GT; i <= AOP_QUIET; i++)
        if (strcmp(s, ALERT_OP_NAMES[i]) == 0) return (AlertOp)i;
    return AOP_NEVER;
}

inline bool alertOpIsChange(AlertOp op) { return op == AOP_DROP || op == AOP_RISE; }

/// Seconds from `then` to `now`, negative when `then` is ahead: the stamps
/// come from several sensors and are not in order to the second.
inline int32_t alertSecs(uint32_t now, uint32_t then) { return (int32_t)(now - then); }

/// The last three hours of one sensor's metric.
struct AlertTrend {
    char     sensor[17] = {};
    char     metric[16] = {};
    bool     used       = false;
    uint16_t count      = 0;            ///< readings in the slot being filled
    uint16_t before     = 0;            ///< and in the last one that was
    uint32_t slot       = 0;            ///< its number, ts / ALERT_SLOT_S
    float    mean[ALERT_SLOTS];         ///< by slot % ALERT_SLOTS; NaN for none

    AlertTrend() { clear(); }

    void clear() {
        slot = 0; count = 0; before = 0;
        for (float& m : mean) m = NAN;
    }

    bool is(const char* s, const char* m) const {
        return used && !strcmp(sensor, s) && !strcmp(metric, m);
    }

    void add(float v, uint32_t ts) {
        const uint32_t n = ts / ALERT_SLOT_S;
        if (n < slot) {
            if (slot - n < (uint32_t)ALERT_SLOTS) return;   // a straggler
            clear();                                        // the clock was set back
        }
        if (n > slot) {
            if (n - slot >= (uint32_t)ALERT_SLOTS) clear();
            else for (uint32_t k = slot + 1; k <= n; k++) mean[k % ALERT_SLOTS] = NAN;
            slot   = n;
            before = count;
            count  = 0;
        }
        float& m = mean[slot % ALERT_SLOTS];
        if (count == 0) m = v;
        else            m += (v - m) / (float)(count + 1);
        if (count < 1000) count++;
    }

    /// How far the newest slot's mean lies below the highest one within
    /// `windowS` (`drop`), or above the lowest. Never negative.
    /// A slot counts as the newest once it has half the readings of the one
    /// before: a single bad first reading must not stand for five minutes.
    float change(uint32_t windowS, bool drop) const {
        uint32_t back = windowS / ALERT_SLOT_S;
        if (back > (uint32_t)(ALERT_SLOTS - 1)) back = ALERT_SLOTS - 1;
        uint32_t at = 0;
        if (2u * count < before)
            for (at = 1; at < back && at < slot && isnan(mean[(slot - at) % ALERT_SLOTS]); ) at++;
        const float now = mean[(slot - at) % ALERT_SLOTS];
        if (isnan(now)) return 0.0f;
        float best = 0.0f;
        for (uint32_t k = at + 1; k <= back && k <= slot; k++) {
            const float m = mean[(slot - k) % ALERT_SLOTS];
            if (isnan(m)) continue;
            const float d = drop ? m - now : now - m;
            if (d > best) best = d;
        }
        return best;
    }
};

struct AlertCond {
    char     sensor[17] = {};
    char     metric[16] = {};
    AlertOp  op         = AOP_GT;
    bool     met        = false;    ///< as of the last reading
    uint16_t windowS    = 0;        ///< for a change; at most ALERT_MAX_WINDOW_S
    uint16_t gapS       = 0;        ///< between the last two readings; 0 for unknown
    float    value      = 0.0f;
    float    last       = 0.0f;     ///< the reading, or how far it has moved
    uint32_t seenTs     = 0;        ///< when `last` was measured; 0 for never
    uint32_t quietS     = 0;        ///< for AOP_QUIET: seconds without a reading
    bool     fresh      = true;     ///< and a reading since the last count

    bool is(const char* s, const char* m) const {
        return !strcmp(sensor, s) && !strcmp(metric, m);
    }

    /// Whether it asks the same thing; its state is no part of that.
    bool same(const AlertCond& o) const {
        return is(o.sensor, o.metric) && op == o.op && value == o.value && windowS == o.windowS;
    }

    /// Whether a value of the one reads the same under the other: the limit
    /// may differ, and > or < do not matter to a plain reading.
    bool measuresLike(const AlertCond& o) const {
        if (strcmp(metric, o.metric) != 0) return false;
        if (!alertOpIsChange(op) && !alertOpIsChange(o.op)) return true;
        return op == o.op && windowS == o.windowS;
    }

    /// Take one of this condition's own readings. `t` is its history, already
    /// holding this reading; nullptr when there is none.
    void feed(float v, uint32_t ts, const AlertTrend* t) {
        // An older stamp is taken as it is: it may be the clock set back, and
        // holding on to the later one would keep the condition met for good.
        const int32_t gap = seenTs ? alertSecs(ts, seenTs) : 0;
        if (gap > 0) gapS = (uint16_t)(gap > 0xFFFF ? 0xFFFF : gap);
        seenTs = ts;
        if (alertOpIsChange(op)) {
            last = t ? t->change(windowS, op == AOP_DROP) : 0.0f;
            // It lets go only a fifth below the limit: a move that hovers at
            // it would otherwise raise the same alert again and again.
            met = value > 0.0f && last >= (met ? value * 0.8f : value);
            return;
        }
        last = v;
        switch (op) {
            case AOP_GT: met = v >  value; break;
            case AOP_LT: met = v <  value; break;
            case AOP_GE: met = v >= value; break;
            case AOP_LE: met = v <= value; break;
            case AOP_EQ: met = fabsf(v - value) < 0.001f; break;
            default:     met = false;
        }
    }

    /// AOP_QUIET is about the whole sensor: `metric` is empty, `value` and
    /// `last` are in minutes. The silence is counted and not worked out from
    /// stamps: those are the sensor's own, and the clock may be set meanwhile.
    void heard() { quietS = 0; last = 0.0f; met = false; fresh = true; }

    /// The seconds since the last count are partly from before the reading, so
    /// the first ones after it are left out: up to a tick late, never early.
    void addQuiet(uint32_t seconds) {
        if (fresh) { fresh = false; return; }
        quietS = seconds > UINT32_MAX - quietS ? UINT32_MAX : quietS + seconds;
        last   = (float)quietS / 60.0f;
        met    = value > 0.0f && (float)quietS >= value * 60.0f;
    }

    bool holds(uint32_t now) const {
        if (op == AOP_QUIET) return met;     // silence does not go stale
        const int32_t two = 2 * (int32_t)gapS;
        return met && seenTs && alertSecs(now, seenTs) <= (two > ALERT_STALE_S ? two : ALERT_STALE_S);
    }
};
