// ============================================================================
// src/modules/ForecastRetry.h — how long after an attempt the next forecast
// fetch may start
//
// The configured interval after a good one. After a failure 2, 4, 8 … minutes,
// never longer than the interval: one timeout used to leave the dashboard
// without a forecast, or with an old one, for the full half hour (up to six,
// as configured).
// ============================================================================
#pragma once

#include <stdint.h>

inline uint32_t forecastWaitMs(uint32_t intervalMs, uint32_t failures) {
    if (failures == 0) return intervalMs;
    const uint32_t shift = failures < 8 ? failures - 1 : 7;
    const uint32_t wait  = (2UL * 60000UL) << shift;
    return wait < intervalMs ? wait : intervalMs;
}
