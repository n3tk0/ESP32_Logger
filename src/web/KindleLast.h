// ============================================================================
// src/web/KindleLast.h
//
// The last reading of each of the dashboard's eleven places, how old it is,
// and what its caption says about that. Arduino-free: test_kindle_last.cpp.
//
// WHY A COPY PER PLACE. The page used to look each reading up in the web ring,
// which holds the last N readings of EVERY sensor — about two and a half
// minutes on a C3 with sixteen metrics every ten seconds. A sensor on a
// five-minute interval was therefore on the page less than half the time and
// its place closed up behind it for the rest, and a node that stopped left its
// last values standing unmarked until they fell out of the ring, and then no
// trace of itself at all.
// ============================================================================
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "DashboardStrings.h"
#include "KindleFlow.h"
#include "KindleSlots.h"

/// From here a reading's age is said beside it whether or not the place asked.
#ifndef KINDLE_OLD_SEC
#  define KINDLE_OLD_SEC  (30u * 60u)
#endif
/// And from here a dash is drawn in place of the value: nobody should plan
/// around a pressure from this morning, however clearly it is dated.
#ifndef KINDLE_GONE_SEC
#  define KINDLE_GONE_SEC (3u * 3600u)
#endif

enum KdAge : uint8_t { KDA_FRESH = 0, KDA_OLD = 1, KDA_GONE = 2 };

/// Seconds since `ts`, or 0 when that cannot be said: no stamp, a clock that
/// was not set on one side or the other, or a stamp ahead of ours.
inline uint32_t kdAgeSec(uint32_t ts, uint32_t now) {
    const uint32_t REAL = 1600000000u;
    return (ts < REAL || now < REAL || now <= ts) ? 0u : now - ts;
}

/// The age of a reading heard `heard` seconds into this uptime, which is now
/// `up`: the older of what the two clocks say. Before the time is set the
/// stamps say nothing, and a sensor that has stopped would stay fresh for good.
inline uint32_t kdHeardAge(uint32_t ts, uint32_t now, uint32_t heard, uint32_t up) {
    const uint32_t byStamp = kdAgeSec(ts, now), byUptime = up > heard ? up - heard : 0u;
    return byStamp > byUptime ? byStamp : byUptime;
}

inline KdAge kdAgeState(uint32_t age) {
    return age >= KINDLE_GONE_SEC ? KDA_GONE : age >= KINDLE_OLD_SEC ? KDA_OLD : KDA_FRESH;
}

/// "35 мин", "5 ч", "3 дни": an age with nothing round it.
inline void kdAgeShort(char* out, size_t n, uint32_t age) {
    const unsigned mins = age / 60u;
    if (mins < 60)           snprintf(out, n, "%u%s", mins, KD_T(" min", " мин"));
    else if (mins < 48 * 60) snprintf(out, n, "%u%s", mins / 60, KD_T(" h", " ч"));
    else                     snprintf(out, n, "%u%s", mins / 1440, KD_T(" days", " дни"));
}

/// "-0.0" and "-0" are how printf writes a reading a hair under zero. Takes
/// the sign off a number that has nothing but zeros in it.
inline void kdTrimNegZero(char* s) {
    if (*s != '-') return;
    for (const char* p = s + 1; *p; p++) if (*p >= '1' && *p <= '9') return;
    memmove(s, s + 1, strlen(s));
}

/// What a firing alert says after a caption: "> 25", the rule's own limit.
/// Signs and not words: they are the same in both languages, and short enough
/// for a cell. "≥" is not in every face the reader has.
inline void kdAlertText(char* out, size_t n, const char* op, float limit) {
    const double v = (double)limit;
    snprintf(out, n, (v >= 1000.0 || v <= -1000.0) ? "%c %.0f" : "%c %.4g", *op, v);
}

/// The same for a rule on a change: "-3.6/3h", so much down within so long.
inline void kdAlertChangeText(char* out, size_t n, bool drop, float by, uint32_t windowS) {
    const unsigned mins = windowS / 60;
    if (mins % 60) snprintf(out, n, "%c%.3g/%u%s", drop ? '-' : '+', (double)by, mins, KD_T("m", "м"));
    else           snprintf(out, n, "%c%.3g/%u%s", drop ? '-' : '+', (double)by, mins / 60, KD_T("h", "ч"));
}

/// And how far it has moved, for the strip across the top: "-4.2 hPa in 3 h".
inline void kdAlertMovedText(char* out, size_t n, bool drop, float by, int decimals,
                             const char* unit, uint32_t windowS) {
    const unsigned mins = windowS / 60;
    const bool part = mins % 60 != 0;
    snprintf(out, n, "%c%.*f%s%s %s %u %s", drop ? '-' : '+', decimals, (double)by,
             strncmp(unit, "\xC2\xB0", 2) == 0 || !unit[0] ? "" : " ", unit, KD_T("in", "за"),
             part ? mins : mins / 60, part ? KD_T("min", "мин") : KD_T("h", "ч"));
}

/// And for a sensor that has gone silent: "no data for 42 min".
inline void kdAlertQuietText(char* out, size_t n, float minutes) {
    if (!(minutes > 0.0f)) minutes = 0.0f;
    // Rounded as the web page rounds it (_quietText in iot-extensions.js).
    const unsigned tenths = (unsigned)(minutes * 10.0f + 0.5f);
    const unsigned tenth  = tenths < 100 ? tenths % 10 : 0u;
    const unsigned mins   = tenths < 100 ? tenths / 10 : (unsigned)(minutes + 0.5f);
    if (tenth) {        // "1.5 min": only short ones say more than whole minutes
        snprintf(out, n, "%s %u.%u %s", KD_T("no data for", "няма данни от"), mins, tenth, KD_T("min", "мин"));
        return;
    }
    const bool hours = mins >= 120;
    snprintf(out, n, "%s %u %s", KD_T("no data for", "няма данни от"), hours ? mins / 60 : mins,
             hours ? KD_T("h", "ч") : KD_T("min", "мин"));
}

// ---------------------------------------------------------------------------
// The copies
// ---------------------------------------------------------------------------
struct KdLast {
    uint32_t key = 0;        ///< whose reading it is — kdLastKey(); 0 for none
    float    value = 0;
    uint32_t ts = 0;
    uint32_t heard = 0;      ///< uptime when it came, in seconds — kdHeardAge()
    char     unit[12] = {0};
    bool     amb = false;    ///< humidity: the self-heating-corrected figure
};

/// Which sensor and metric a place names. A place pointed at something else
/// must not show the last thing it held, and this is what notices.
inline uint32_t kdLastKey(const KindleSlot& s) {
    uint32_t h = 2166136261u;
    for (const char* p = s.sensorId; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    h = (h ^ 0xFFu) * 16777619u;
    for (const char* p = s.metric; *p; p++)   h = (h ^ (uint8_t)*p) * 16777619u;
    return h ? h : 1u;
}

/// Offer one reading to one place. A plain "humidity" takes the corrected
/// figure when the sensor sends one, and the raw one only when that has
/// stopped coming: the page's rule for as long as it has had one.
inline bool kdLastOffer(KdLast& e, const KindleSlot& s, const char* sensorId,
                        const char* metric, const char* unit, float value, uint32_t ts,
                        uint32_t up) {
    if (!s.used() || strcmp(s.sensorId, sensorId) != 0) return false;
    bool amb = false;
    if (strcmp(s.metric, metric) != 0) {
        if (strcmp(s.metric, "humidity") != 0 || strcmp(metric, "humidity_amb") != 0) return false;
        amb = true;
    }
    const uint32_t key = kdLastKey(s);
    if (!amb && e.key == key && e.amb && ts < e.ts + 600u) return false;
    e.key = key;
    e.value = value;
    e.ts = ts;
    e.heard = up;
    e.amb = amb;
    strncpy(e.unit, unit ? unit : "", sizeof(e.unit) - 1);
    e.unit[sizeof(e.unit) - 1] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// Captions
// ---------------------------------------------------------------------------
/// How much wider than the estimate a caption is taken to come out, in per
/// cent: the reader's own faces set capitals wider than the browser's serif.
static const unsigned KDC_CAP_PCT = 115;
/// The tendency arrow after a wall caption, air included, in mille of its
/// size — what update_dash.sh's draw_zones() counts for it.
static const unsigned KDC_ARROW   = 1500;

inline int kdCapWidth(unsigned mille, int sz) { return (int)(mille * KDC_CAP_PCT * (unsigned)sz / 100000u); }

/// Make a caption fit its cell. `label` (already upper case) is followed by
/// `tail`, which is never shortened, and by the arrow when `arrow`. The type
/// comes down to `minSz` first; only then does the label lose letters, for a
/// "…" that says it did. Returns the size to set it at.
inline int kdCaptionFit(char* label, size_t cap, const char* tail, bool arrow,
                        int cellW, int sz, int minSz) {
    const unsigned rest = kdAdvanceMille(tail) + (arrow ? KDC_ARROW : 0u);
    unsigned w = kdAdvanceMille(label) + rest;
    if (kdCapWidth(w, sz) <= cellW) return sz;
    while (sz > minSz && kdCapWidth(w, sz) > cellW) sz--;
    if (kdCapWidth(w, sz) <= cellW) return sz;
    size_t len = strlen(label);
    while (len > 2) {
        // One letter off the end, whole: back over its continuation bytes.
        do len--; while (len > 0 && ((uint8_t)label[len] & 0xC0) == 0x80);
        while (len > 0 && label[len - 1] == ' ') len--;
        if (len + 4 > cap) continue;
        memcpy(label + len, "\xE2\x80\xA6", 4);
        w = kdAdvanceMille(label) + rest;
        if (kdCapWidth(w, sz) <= cellW) break;
    }
    return sz;
}
