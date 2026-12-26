// Host unit tests for src/web/KindleLast.h
//
// What the e-ink page does with a reading that has stopped being new:
//
//   • how old it is, never negative and never invented from a clock that was
//     not set on one side;
//   • the last value of each place, which must survive a sensor slower than the
//     web ring is long, and must NOT survive the place being pointed at
//     something else;
//   • the corrected humidity over the raw one, for as long as it keeps coming;
//   • a caption that has the age after it still fits its cell, and is cut
//     between letters when no size is small enough.
#include <stdint.h>
#include <string.h>

#include "src/web/KindleLast.h"
#include "check.h"

static const uint32_t NOW = 1766500000u;

static KindleSlot slot(const char* sensor, const char* metric) {
    KindleSlot s;
    strncpy(s.sensorId, sensor, sizeof(s.sensorId) - 1);
    strncpy(s.metric, metric, sizeof(s.metric) - 1);
    return s;
}

static void test_age() {
    CHECK_EQ(kdAgeSec(NOW - 90, NOW), 90u);
    CHECK_EQ(kdAgeSec(NOW + 5, NOW), 0u);     // a node a little ahead of us
    CHECK_EQ(kdAgeSec(0, NOW), 0u);
    CHECK_EQ(kdAgeSec(NOW, 1234), 0u);        // our own clock not set yet
    // The clock was never set, or only after the sensor stopped: uptime tells.
    CHECK_EQ(kdHeardAge(100, 20000, 99, 19999), 19900u);
    CHECK_EQ(kdHeardAge(100, NOW, 99, 19999), 19900u);
    CHECK_EQ(kdHeardAge(NOW - 90, NOW, 500, 510), 90u);  // came late
    CHECK_EQ(kdHeardAge(NOW, NOW, 510, 510), 0u);
    CHECK_EQ(kdAgeState(0), KDA_FRESH);
    CHECK_EQ(kdAgeState(KINDLE_OLD_SEC - 1), KDA_FRESH);
    CHECK_EQ(kdAgeState(KINDLE_OLD_SEC), KDA_OLD);
    CHECK_EQ(kdAgeState(KINDLE_GONE_SEC - 1), KDA_OLD);
    CHECK_EQ(kdAgeState(KINDLE_GONE_SEC), KDA_GONE);
}

static void test_age_words() {
    char b[24];
    kdLangBegin(KLANG_EN);
    kdAgeShort(b, sizeof(b), 35 * 60);       CHECK_STREQ(b, "35 min");
    kdAgeShort(b, sizeof(b), 59 * 60 + 59);  CHECK_STREQ(b, "59 min");
    kdAgeShort(b, sizeof(b), 3600);          CHECK_STREQ(b, "1 h");
    kdAgeShort(b, sizeof(b), 48 * 3600 - 1); CHECK_STREQ(b, "47 h");
    kdLangBegin(KLANG_BG);
    kdAgeShort(b, sizeof(b), 5 * 3600);      CHECK_STREQ(b, "5 ч");
    kdAgeShort(b, sizeof(b), 48 * 3600);     CHECK_STREQ(b, "2 дни");
}

static void test_no_negative_zero() {
    const char* const t[][2] = {{"-0.0", "0.0"}, {"-0", "0"}, {"-0.00", "0.00"}, {"-0.1", "-0.1"},
                                {"-10", "-10"}, {"0.0", "0.0"}, {"", ""}, {"-7.5", "-7.5"}};
    for (auto& c : t) {
        char b[16];
        strcpy(b, c[0]);
        kdTrimNegZero(b);
        CHECK_STREQ(b, c[1]);
    }
}

static void test_the_last_reading_of_a_place() {
    KdLast e;
    KindleSlot s = slot("out", "temperature");
    CHECK(!kdLastOffer(e, s, "in", "temperature", "C", 1.0f, NOW, 0));
    CHECK(!kdLastOffer(e, s, "out", "pressure", "hPa", 1.0f, NOW, 0));
    CHECK_EQ(e.key, 0u);
    CHECK(kdLastOffer(e, s, "out", "temperature", "C", 8.4f, NOW, 7));
    CHECK_EQ(e.heard, 7u);
    CHECK_EQ(e.key, kdLastKey(s));
    CHECK(e.value == 8.4f && e.ts == NOW);
    // The place is pointed at something else: what it holds is not that.
    CHECK(e.key != kdLastKey(slot("out", "dew_point")));
    CHECK(e.key != kdLastKey(slot("in", "temperature")));
    // Where the sensor ends and the metric begins is part of the key.
    CHECK(kdLastKey(slot("ab", "c")) != kdLastKey(slot("a", "bc")));
    // An empty place takes nothing, and a long unit is cut, not run over.
    KindleSlot none;
    CHECK(!kdLastOffer(e, none, "", "", "", 1.0f, NOW, 0));
    CHECK(kdLastOffer(e, s, "out", "temperature", "a-very-long-unit", 1.0f, NOW, 0));
    CHECK_EQ(strlen(e.unit), sizeof(e.unit) - 1);
    CHECK(kdLastOffer(e, s, "out", "temperature", nullptr, 1.0f, NOW, 0));
    CHECK_STREQ(e.unit, "");
}

static void test_corrected_humidity_is_preferred() {
    KdLast e;
    const KindleSlot s = slot("bme", "humidity");
    CHECK(kdLastOffer(e, s, "bme", "humidity", "%", 30, NOW, 0));
    CHECK(kdLastOffer(e, s, "bme", "humidity_amb", "%", 44, NOW, 0));
    CHECK(!kdLastOffer(e, s, "bme", "humidity", "%", 31, NOW + 10, 0));
    CHECK(e.value == 44.0f);
    // It has stopped coming: the raw one is better than an old one.
    CHECK(kdLastOffer(e, s, "bme", "humidity", "%", 32, NOW + 601, 0));
    CHECK(e.value == 32.0f && !e.amb);
    // A place that names the corrected one itself never takes the raw.
    KdLast a;
    CHECK(!kdLastOffer(a, slot("bme", "humidity_amb"), "bme", "humidity", "%", 1, NOW, 0));
}

static void test_alert_words() {
    char b[12];
    kdAlertText(b, sizeof(b), ">", 25.0f);      CHECK_STREQ(b, "> 25");
    kdAlertText(b, sizeof(b), "<=", -2.5f);     CHECK_STREQ(b, "< -2.5");
    kdAlertText(b, sizeof(b), "==", 0.0f);      CHECK_STREQ(b, "= 0");
    kdAlertText(b, sizeof(b), ">", 1013.25f);   CHECK_STREQ(b, "> 1013");
    kdAlertText(b, sizeof(b), "<", 29.92f);     CHECK_STREQ(b, "< 29.92");
    kdAlertText(b, sizeof(b), ">", 100000.0f);  CHECK_STREQ(b, "> 100000");
    kdAlertChangeText(b, sizeof(b), true,  3.6f, 10800);  CHECK_STREQ(b, KD_T("-3.6/3h", "-3.6/3ч"));
    kdAlertChangeText(b, sizeof(b), false, 10.0f, 1800);  CHECK_STREQ(b, KD_T("+10/30m", "+10/30м"));
    char m[40];
    kdAlertMovedText(m, sizeof(m), true, 4.24f, 1, "hPa", 10800);
    CHECK_STREQ(m, KD_T("-4.2 hPa in 3 h", "-4.2 hPa за 3 ч"));
    kdAlertMovedText(m, sizeof(m), true, 0.0472f, 3, "inHg", 10800);
    CHECK_STREQ(m, KD_T("-0.047 inHg in 3 h", "-0.047 inHg за 3 ч"));
    kdAlertMovedText(m, sizeof(m), false, 3.0f, 1, "\xC2\xB0", 1800);
    CHECK_STREQ(m, KD_T("+3.0\xC2\xB0 in 30 min", "+3.0\xC2\xB0 за 30 мин"));
    kdAlertQuietText(m, sizeof(m), 1.5f);
    CHECK_STREQ(m, KD_T("no data for 1.5 min", "няма данни от 1.5 мин"));
    kdAlertQuietText(m, sizeof(m), 1.3f);                 // 1.29999995 in a float
    CHECK_STREQ(m, KD_T("no data for 1.3 min", "няма данни от 1.3 мин"));
    kdAlertQuietText(m, sizeof(m), 70.0f / 60.0f);
    CHECK_STREQ(m, KD_T("no data for 1.2 min", "няма данни от 1.2 мин"));
    kdAlertQuietText(m, sizeof(m), 9.97f);
    CHECK_STREQ(m, KD_T("no data for 10 min", "няма данни от 10 мин"));
    kdAlertQuietText(m, sizeof(m), 42.3f);
    CHECK_STREQ(m, KD_T("no data for 42 min", "няма данни от 42 мин"));
    kdAlertQuietText(m, sizeof(m), 71582788.0f);          // the longest there is, whole
    CHECK_STREQ(m, KD_T("no data for 1193046 h", "няма данни от 1193046 ч"));
}

static void test_caption_fit() {
    char b[48];
    strcpy(b, "PRESSURE");
    CHECK_EQ(kdCaptionFit(b, sizeof(b), "", false, 200, 14, 11), 14);
    CHECK_STREQ(b, "PRESSURE");
    // With an age after it the type goes down, no further than it has to.
    for (int w = 60; w < 260; w += 7) {
        strcpy(b, "НАЛЯГАНЕ НАВЪН");
        const char* tail = " · 35 МИН";
        const int sz = kdCaptionFit(b, sizeof(b), tail, true, w, 22, 14);
        CHECK(sz >= 14 && sz <= 22);
        const unsigned full = kdAdvanceMille("НАЛЯГАНЕ НАВЪН") + kdAdvanceMille(tail) + KDC_ARROW;
        if (sz > 14) CHECK(kdCapWidth(full, sz) <= w);
        if (sz < 22) CHECK(kdCapWidth(full, sz + 1) > w);
        // Cut, if at all, between letters: no lead byte left on its own.
        for (const char* p = b; *p; p++)
            if (((uint8_t)*p & 0xE0) == 0xC0) CHECK(((uint8_t)p[1] & 0xC0) == 0x80);
    }
    // Room for nothing: it ends, and the buffer is whole.
    strcpy(b, "ВЛАЖНОСТ");
    kdCaptionFit(b, sizeof(b), "", false, 1, 14, 11);
    CHECK(strlen(b) < sizeof(b));
}

int main() {
    RUN(test_age);
    RUN(test_age_words);
    RUN(test_no_negative_zero);
    RUN(test_the_last_reading_of_a_place);
    RUN(test_corrected_humidity_is_preferred);
    RUN(test_alert_words);
    RUN(test_caption_fit);
    return SUMMARY();
}
