#pragma once
// ============================================================================
// src/alerts/AlertCond.h
//
// One condition of an alert rule, and the short history that a condition on a
// change needs. Nothing here knows about tasks, files or the web, so
// tests/host/test_alert_engine.cpp drives it as AlertEngine does.
//
// A condition compares either the reading itself ("humidity above 70") or how
// far it has moved within a window ("pressure down by 3.6 over 3 h").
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
/// sleeps between readings.
constexpr int32_t  ALERT_STALE_S      = 5400;

enum AlertOp : uint8_t { AOP_NEVER, AOP_GT, AOP_LT, AOP_GE, AOP_LE, AOP_EQ, AOP_DROP, AOP_RISE };

constexpr const char* ALERT_OP_NAMES[] = { "", ">", "<", ">=", "<=", "==", "drop", "rise" };

/// An operator nobody knows stays a condition that never holds.
inline AlertOp alertOpParse(const char* s) {
    for (int i = AOP_GT; i <= AOP_RISE; i++)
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
    uint32_t slot       = 0;            ///< its number, ts / ALERT_SLOT_S
    float    mean[ALERT_SLOTS];         ///< by slot % ALERT_SLOTS; NaN for none

    AlertTrend() { clear(); }

    void clear() {
        slot = 0; count = 0;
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
            slot  = n;
            count = 0;
        }
        float& m = mean[slot % ALERT_SLOTS];
        if (count == 0) m = v;
        else            m += (v - m) / (float)(count + 1);
        if (count < 1000) count++;
    }

    /// How far the newest slot's mean lies below the highest one within
    /// `windowS` (`drop`), or above the lowest. Never negative.
    float change(uint32_t windowS, bool drop) const {
        const float now = mean[slot % ALERT_SLOTS];
        if (isnan(now)) return 0.0f;
        float best = 0.0f;
        uint32_t back = windowS / ALERT_SLOT_S;
        if (back > (uint32_t)(ALERT_SLOTS - 1)) back = ALERT_SLOTS - 1;
        for (uint32_t k = 1; k <= back && k <= slot; k++) {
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
    float    value      = 0.0f;
    float    last       = 0.0f;     ///< the reading, or how far it has moved
    uint32_t seenTs     = 0;        ///< when `last` was measured; 0 for never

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

    bool holds(uint32_t now) const {
        return met && seenTs && alertSecs(now, seenTs) <= ALERT_STALE_S;
    }
};
