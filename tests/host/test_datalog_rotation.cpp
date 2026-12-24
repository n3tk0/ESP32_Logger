// src/storage/DatalogRotation.h: when the data log starts a new file by date.
#include <cstdlib>
#include "check.h"
#include "src/storage/DatalogRotation.h"

static uint32_t at(int y, int mo, int d, int h, int mi) {   // local time
    struct tm t = {};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d;
    t.tm_hour = h; t.tm_min = mi; t.tm_isdst = -1;
    return (uint32_t)mktime(&t);
}

static void test_pending_rows_written_after_midnight() {
    struct tm lt;
    const uint32_t last  = at(2026, 12, 23, 23, 58);
    const uint32_t wrote = at(2026, 12, 24, 0, 2);
    // By the file's time alone the day "did not change". The last row decides.
    CHECK(dlDateRotates(ROTATION_DAILY, last, wrote, at(2026, 12, 24, 0, 3), &lt));
    CHECK_EQ(lt.tm_mday, 23);
    CHECK(!dlDateRotates(ROTATION_DAILY, at(2026, 12, 24, 0, 3), wrote,
                         at(2026, 12, 24, 0, 4), &lt));
}

static void test_first_write_after_boot_uses_the_file_time() {
    struct tm lt;
    CHECK(dlDateRotates(ROTATION_DAILY, 0, at(2026, 12, 22, 12, 0), at(2026, 12, 24, 9, 0), &lt));
    CHECK_EQ(lt.tm_mday, 22);
    CHECK(!dlDateRotates(ROTATION_DAILY, 0, at(2026, 12, 24, 1, 0), at(2026, 12, 24, 9, 0), &lt));
}

static void test_week_and_month() {
    struct tm lt;   // 2026-12-20 is a Sunday
    CHECK(dlDateRotates(ROTATION_WEEKLY, at(2026, 12, 20, 23, 0), 0, at(2026, 12, 21, 0, 1), &lt));
    CHECK(!dlDateRotates(ROTATION_WEEKLY, at(2026, 12, 21, 1, 0), 0, at(2026, 12, 27, 23, 59), &lt));
    CHECK(!dlDateRotates(ROTATION_WEEKLY, at(2026, 12, 31, 12, 0), 0, at(2027, 1, 1, 12, 0), &lt));
    CHECK(dlDateRotates(ROTATION_MONTHLY, at(2026, 12, 31, 23, 59), 0, at(2027, 1, 1, 0, 0), &lt));
    CHECK_EQ(lt.tm_mon, 11);
    CHECK(!dlDateRotates(ROTATION_MONTHLY, at(2026, 12, 1, 0, 0), 0, at(2026, 12, 31, 23, 59), &lt));
}

static void test_no_rotation_without_a_clock_or_by_choice() {
    struct tm lt;
    const uint32_t now = at(2026, 12, 24, 9, 0);
    CHECK(!dlDateRotates(ROTATION_DAILY, 0, 0, now, &lt));
    CHECK(!dlDateRotates(ROTATION_DAILY, 500, 500, now, &lt));
    CHECK(!dlDateRotates(ROTATION_DAILY, now, now, 500, &lt));
    CHECK(!dlDateRotates(ROTATION_NONE, now - 400000, now, now, &lt));
    CHECK(!dlDateRotates(ROTATION_SIZE, now - 400000, now, now, &lt));
}

static void test_a_late_row_does_not_close_the_new_file() {
    struct tm lt;
    const uint32_t today = at(2026, 12, 24, 0, 1), late = at(2026, 12, 23, 23, 59);
    CHECK(!dlDateRotates(ROTATION_DAILY, today, today, late, &lt));
    CHECK_EQ(dlNewestRow(today, late), today);
    CHECK(!dlDateRotates(ROTATION_DAILY, dlNewestRow(today, late), 0, today + 60, &lt));
    CHECK_EQ(dlNewestRow(late, today), today);
    CHECK_EQ(dlNewestRow(0, today), today);
    // A clock that ran years ahead and was put right.
    const uint32_t wrong = at(2035, 1, 1, 0, 0);
    CHECK(!dlDateRotates(ROTATION_DAILY, wrong, wrong, today, &lt));
    CHECK_EQ(dlNewestRow(wrong, today), today);
}

int main() {
    setenv("TZ", "EET-2EEST,M3.5.0/3,M10.5.0/4", 1);
    tzset();
    RUN(test_pending_rows_written_after_midnight);
    RUN(test_first_write_after_boot_uses_the_file_time);
    RUN(test_week_and_month);
    RUN(test_no_rotation_without_a_clock_or_by_choice);
    RUN(test_a_late_row_does_not_close_the_new_file);
    return SUMMARY();
}
