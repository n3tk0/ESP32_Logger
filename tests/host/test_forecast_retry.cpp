// src/modules/ForecastRetry.h: how soon a failed forecast fetch is repeated.
#include "check.h"
#include "src/modules/ForecastRetry.h"

static const uint32_t MIN = 60000UL;

static void test_backs_off_up_to_the_interval() {
    CHECK_EQ(forecastWaitMs(30 * MIN, 0), 30 * MIN);
    CHECK_EQ(forecastWaitMs(30 * MIN, 1), 2 * MIN);
    CHECK_EQ(forecastWaitMs(30 * MIN, 2), 4 * MIN);
    CHECK_EQ(forecastWaitMs(30 * MIN, 4), 16 * MIN);
    CHECK_EQ(forecastWaitMs(30 * MIN, 5), 30 * MIN);
    CHECK_EQ(forecastWaitMs(1 * MIN, 1), 1 * MIN);
}

static void test_never_overflows() {
    for (uint32_t n = 1; n < 100; n++) {
        CHECK(forecastWaitMs(360 * MIN, n) <= 360 * MIN);
        CHECK(forecastWaitMs(360 * MIN, n) >= 2 * MIN);
    }
    CHECK_EQ(forecastWaitMs(360 * MIN, 0xFFFFFFFFu), 256 * MIN);
}

int main() {
    RUN(test_backs_off_up_to_the_interval);
    RUN(test_never_overflows);
    return SUMMARY();
}
