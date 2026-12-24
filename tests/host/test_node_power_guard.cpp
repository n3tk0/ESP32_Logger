// When the battery node does not even try (node_espnow/src/PowerGuard.h), and
// how often an unpaired one looks for a collector (Rescan.h).
#include "node_espnow/src/PowerGuard.h"
#include "node_espnow/src/Rescan.h"
#include "check.h"

using namespace enpower;

static void test_a_brownout_costs_an_hour_on_a_battery_only() {
    uint8_t crashes = 0;
    CHECK(onStart(Start::Brownout, crashes, true) == Verdict::SleepBrownout);
    CHECK(onStart(Start::Brownout, crashes, false) == Verdict::Go);
    CHECK_EQ(crashes, 0);
}

static void test_three_crashes_then_one_try_an_hour() {
    uint8_t crashes = 0;
    CHECK(onStart(Start::Normal, crashes, true) == Verdict::Go);
    CHECK(onStart(Start::Crash, crashes, true) == Verdict::Go);
    CHECK(onStart(Start::Crash, crashes, true) == Verdict::Go);
    CHECK(onStart(Start::Crash, crashes, true) == Verdict::SleepCrashes);
    CHECK(onStart(Start::Normal, crashes, true) == Verdict::Go);          // an hour later
    CHECK(onStart(Start::Crash, crashes, true) == Verdict::SleepCrashes);
    for (int i = 0; i < 600; i++) CHECK(onStart(Start::Crash, crashes, false) == Verdict::Go);
    CHECK_EQ(crashes, 0xFF);
}

static void test_the_cutoff_needs_a_measured_voltage() {
    CHECK(!tooLow(0, true));       // no divider fitted
    CHECK(!tooLow(1800, true));    // a floating pin
    CHECK(tooLow(2500, true));
    CHECK(tooLow(3199, true));
    CHECK(!tooLow(3200, true));
    CHECK(!tooLow(3000, false));   // mains
}

static void test_an_unpaired_node_sweeps_eagerly_then_rarely() {
    using namespace enrescan;
    CHECK(sweepDue(0, 0, 60));
    CHECK(sweepDue(SWEEP_EAGER - 1, 0, 60));
    CHECK(!sweepDue(SWEEP_EAGER, 14, 60));
    CHECK(sweepDue(SWEEP_EAGER, 15, 60));
    CHECK(sweepDue(SWEEP_EAGER, 1, 1800));   // a long interval is spacing enough
}

int main() {
    RUN(test_a_brownout_costs_an_hour_on_a_battery_only);
    RUN(test_three_crashes_then_one_try_an_hour);
    RUN(test_the_cutoff_needs_a_measured_voltage);
    RUN(test_an_unpaired_node_sweeps_eagerly_then_rarely);
    return SUMMARY();
}
