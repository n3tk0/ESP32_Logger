// src/utils/WifiRetry.h: back from the fallback AP to the configured network.
#include "check.h"
#include "src/utils/WifiRetry.h"

static const uint32_t W = WIFI_RETRY_EVERY_MS, C = WIFI_RETRY_CONNECT_MS;

static void test_tries_after_the_wait_and_switches() {
    WifiRetry r;
    CHECK_EQ(r.step(1000, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(1000 + W - 1, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(1000 + W, 0, false, false), WifiRetry::TRY);
    CHECK(r.trying());
    CHECK_EQ(r.step(1000 + W + 500, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(1000 + W + 900, 0, true, false), WifiRetry::SWITCH);
    CHECK(!r.trying());
}

static void test_gives_up_and_waits_the_full_time_again() {
    WifiRetry r;
    r.step(0, 0, false, false);
    CHECK_EQ(r.step(W, 0, false, false), WifiRetry::TRY);
    CHECK_EQ(r.step(W + C - 1, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(W + C, 0, false, false), WifiRetry::GIVE_UP);
    CHECK_EQ(r.step(W + C + W - 1, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(W + C + W, 0, false, false), WifiRetry::TRY);
}

static void test_a_phone_on_the_ap_comes_first() {
    WifiRetry r;
    r.step(0, 0, false, false);
    CHECK_EQ(r.step(W - 1, 1, false, false), WifiRetry::NONE);   // joins just before
    CHECK_EQ(r.step(W, 0, false, false), WifiRetry::NONE);       // wait starts over
    CHECK_EQ(r.step(2 * W - 1, 0, false, false), WifiRetry::TRY);
    CHECK_EQ(r.step(2 * W, 1, false, false), WifiRetry::GIVE_UP);   // joins during one
}

static void test_waits_for_the_wifi_test() {
    WifiRetry r;
    r.step(0, 0, false, false);
    CHECK_EQ(r.step(W, 0, false, true), WifiRetry::NONE);
    CHECK_EQ(r.step(W + 1, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(2 * W, 0, false, false), WifiRetry::TRY);
}

static void test_wifi_test_started_during_an_attempt() {
    WifiRetry r;
    r.step(0, 0, false, false);
    CHECK_EQ(r.step(W, 0, false, false), WifiRetry::TRY);
    // Linked, but to the network under test: no SWITCH, and no GIVE_UP later.
    CHECK_EQ(r.step(W + 1000, 0, true, true), WifiRetry::NONE);
    CHECK(!r.trying());
    CHECK_EQ(r.step(W + C + 1000, 0, false, true), WifiRetry::NONE);
    CHECK_EQ(r.step(W + C + 1000 + W, 0, false, false), WifiRetry::TRY);
}

static void test_millis_rollover() {
    WifiRetry r;
    const uint32_t t = 0xFFFFFFFFu - W / 2;
    r.step(t, 0, false, false);
    CHECK_EQ(r.step(t + W - 1, 0, false, false), WifiRetry::NONE);
    CHECK_EQ(r.step(t + W, 0, false, false), WifiRetry::TRY);
}

int main() {
    RUN(test_tries_after_the_wait_and_switches);
    RUN(test_gives_up_and_waits_the_full_time_again);
    RUN(test_a_phone_on_the_ap_comes_first);
    RUN(test_waits_for_the_wifi_test);
    RUN(test_wifi_test_started_during_an_attempt);
    RUN(test_millis_rollover);
    return SUMMARY();
}
