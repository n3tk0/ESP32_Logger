// ============================================================================
// src/storage/DatalogRotation.h — when the data log starts a new file by date
//
// Plain C library time, no Arduino, so tests/host/test_datalog_rotation.cpp
// can run it.
// ============================================================================
#pragma once

#include <stdint.h>
#include <time.h>

#include "../core/Config.h"   // ROTATION_*

// Days since 1970-01-01 of a civil date (Howard Hinnant's algorithm).
inline long dlCivilDays(int y, int m, int d) {
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + (long)doe - 719468L;
}

/// The rotation period a time falls in (local time), -1 without date
/// rotation. `lt` gets the broken-down local time.
inline long dlPeriodOf(uint32_t epoch, uint8_t rotation, struct tm* lt) {
    time_t t = (time_t)epoch;
    localtime_r(&t, lt);
    const long days = dlCivilDays(lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);
    switch (rotation) {
        case ROTATION_DAILY:   return days;
        case ROTATION_WEEKLY:  return (days + 3) / 7;   // weeks start on Monday
        case ROTATION_MONTHLY: return (lt->tm_year + 1900L) * 12 + lt->tm_mon;
        default:               return -1;
    }
}

/// Whether a row of time `epoch` starts a new file, and if so the local date
/// the finished file is named after, in `lt`.
///
/// `lastRow` is the time of the last row this boot wrote to the file, 0 if
/// none. It decides whenever it is known. The file's own time says when it was
/// written TO, not what is in it: rows wait in RAM for a batch, so yesterday's
/// last ones usually go in a few minutes after midnight, the file's time is
/// then already today, and the first row of the new day found "no change".
/// Yesterday and today ended up in one file. `mtime` is only for the first
/// write after a boot.
///
/// Every time must be a real clock time: a row stamped before the clock was
/// set would otherwise start a new file on every write.
inline bool dlDateRotates(uint8_t rotation, uint32_t lastRow, uint32_t mtime,
                          uint32_t epoch, struct tm* lt) {
    constexpr uint32_t REAL = 1000000000UL;
    if (epoch <= REAL) return false;
    const uint32_t prev = lastRow > REAL ? lastRow : mtime;
    if (prev <= REAL) return false;
    const long period = dlPeriodOf(epoch, rotation, lt);
    if (period < 0) return false;
    // Forward only. A row can come late (a water run is stamped with its
    // start): just after midnight it must not close the new day's file.
    return dlPeriodOf(prev, rotation, lt) < period;   // lt: the finished file's date
}

/// The `lastRow` to keep after writing a row of time `epoch`: the newest one.
/// A step back of more than a day is a corrected clock, not a late row, and
/// is followed.
inline uint32_t dlNewestRow(uint32_t lastRow, uint32_t epoch) {
    return epoch > lastRow || lastRow - epoch > 86400UL ? epoch : lastRow;
}
