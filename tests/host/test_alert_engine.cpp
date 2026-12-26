// Host tests for the alert rules: src/alerts/AlertCond.h (one condition, and
// the history behind a change) and src/alerts/AlertEngine.cpp (the rules as
// the Alerts page writes them, fed one reading at a time as ProcessingTask
// does). The storm pair at the end is the two ready-made rules of the page
// (ALERT_READY in www/js/iot-extensions.js) over a made-up afternoon.
#include <Arduino.h>
#include <string>

// The MQTT half needs the WiFi client; the rules do not.
#include "src/core/Config.h"
#undef EXPORT_MQTT_ENABLED
#include "src/alerts/AlertEngine.cpp"
#include "check.h"

// ---- the firmware around it ------------------------------------------------
HostSerial Serial;
SemaphoreHandle_t fsMutex = nullptr;
static std::string g_file;
static bool        g_full = false;     // no room on the disk

bool jsonToFileAtomic(fs::FS&, const char*, JsonVariantConst v, SemaphoreHandle_t) {
    if (g_full) return false;
    g_file.clear();
    serializeJson(v, g_file);
    return true;
}
DeserializationError deserializeJsonFile(JsonDocument& doc, fs::File&, size_t) {
    return deserializeJson(doc, g_file);
}

static const uint32_t T0 = 1766500000u / 300u * 300u;
static fs::FS g_fs;

static bool setRules(AlertEngine& e, const char* rules) {
    std::string s = std::string("{\"rules\":[") + rules + "]}";
    return e.fromJson((const uint8_t*)s.data(), s.size());
}
static void feed(AlertEngine& e, const char* sensor, const char* metric, float v, uint32_t ts) {
    e.evaluate(SensorReading::make(ts, sensor, "t", metric, v, ""), ts);
}
static int toasts(AlertEngine& e, AlertToast* last = nullptr) {
    AlertToast t; int n = 0;
    while (e.popToast(t)) { n++; if (last) *last = t; }
    return n;
}
static bool firing(AlertEngine& e, const char* sensor, const char* metric, uint32_t now) {
    AlertCond c;
    return e.firingRule(sensor, metric, now, c);
}

// ---- the history -----------------------------------------------------------
static void test_trend_measures_from_the_extreme() {
    AlertTrend t;
    t.add(1010, T0);
    CHECK(t.change(10800, true) == 0.0f);              // nothing to compare with
    t.add(1012, T0 + 300);
    t.add(1008, T0 + 600);
    t.add(1009, T0 + 900);                             // up again: the fall still counts
    CHECK(t.change(10800, true) == 3.0f);
    CHECK(t.change(10800, false) == 1.0f);
    CHECK(t.change(300, true) == 0.0f);                // but not in a short window
}

static void test_trend_forgets_and_survives_gaps() {
    AlertTrend t;
    t.add(1012, T0);
    t.add(1008, T0 + ALERT_MAX_WINDOW_S);
    CHECK(t.change(ALERT_MAX_WINDOW_S, true) == 4.0f); // just inside
    t.add(1008, T0 + ALERT_MAX_WINDOW_S + 300);
    CHECK(t.change(ALERT_MAX_WINDOW_S, true) == 0.0f); // just gone
    t.add(1000, T0 + 100000);                          // a day off: nothing older is kept
    CHECK(t.change(ALERT_MAX_WINDOW_S, true) == 0.0f);
    t.add(2000, T0 + 100000 - 600);                    // a straggler is not folded in
    CHECK(t.change(ALERT_MAX_WINDOW_S, true) == 0.0f);
    t.add(990, T0);                                    // the clock was set back
    CHECK(t.change(ALERT_MAX_WINDOW_S, true) == 0.0f);
}

static void test_trend_is_a_mean() {
    AlertTrend t;
    for (int i = 0; i < 30; i++) t.add(1010, T0 + i * 10);
    for (int i = 0; i < 29; i++) t.add(1010, T0 + 300 + i * 10);
    t.add(980, T0 + 590);                              // one bad reading of thirty
    CHECK(t.change(10800, true) < 1.01f);
}

// ---- the rules -------------------------------------------------------------
static const char HOT[] =
    "{\"id\":\"hot\",\"name\":\"Hot\",\"enabled\":true,\"expr\":{\"sensor\":\"in\",\"metric\":\"temperature\","
    "\"op\":\">\",\"value\":30,\"duration_s\":60},\"actions\":[\"toast\"]}";

static void test_a_plain_rule_is_as_it_was() {
    AlertEngine e; e.begin(g_fs);
    CHECK(setRules(e, HOT));
    CHECK(g_file.find("\"and\"") == std::string::npos);
    CHECK(g_file.find("window_s") == std::string::npos);
    feed(e, "in", "temperature", 31, T0);
    CHECK_EQ(toasts(e), 0);
    feed(e, "in", "temperature", 31.5f, T0 + 60);
    AlertToast t;
    CHECK_EQ(toasts(e, &t), 1);
    CHECK(t.values.n == 1 && t.values.v[0] == 31.5f);
    CHECK(firing(e, "in", "temperature", T0 + 61));
    feed(e, "in", "temperature", 32, T0 + 120);
    CHECK_EQ(toasts(e), 0);                            // said once
    feed(e, "in", "temperature", 29, T0 + 180);
    CHECK(!firing(e, "in", "temperature", T0 + 181));
}

static void test_other_rules_keep_their_state() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, HOT);
    feed(e, "in", "temperature", 31, T0);
    feed(e, "in", "temperature", 31, T0 + 60);
    CHECK_EQ(toasts(e), 1);
    std::string two = std::string(HOT) + ",{\"id\":\"x\",\"enabled\":true,\"expr\":{\"sensor\":\"a\",\"metric\":\"b\",\"op\":\">\",\"value\":1}}";
    CHECK(setRules(e, two.c_str()));
    CHECK(firing(e, "in", "temperature", T0 + 61));
    feed(e, "in", "temperature", 31, T0 + 70);
    CHECK_EQ(toasts(e), 0);                            // not raised again
    std::string warmer(HOT); warmer.replace(warmer.find("30"), 2, "35");
    setRules(e, warmer.c_str());
    CHECK(!firing(e, "in", "temperature", T0 + 71));   // this one was changed
}

static void test_what_cannot_be_taken_changes_nothing() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, HOT);
    const std::string before = g_file;
    const std::string c = "{\"sensor\":\"a\",\"metric\":\"b\",\"op\":\">\",\"value\":1}";
    CHECK(!setRules(e, ("{\"id\":\"four\",\"expr\":" + c + ",\"and\":[" + c + "," + c + "," + c + "]}").c_str()));
    CHECK(!setRules(e, "{\"name\":\"no id\"}"));
    CHECK(!e.fromJson((const uint8_t*)"{\"rule_id\":\"hot\"}", 17));
    CHECK(!setRules(e, "{\"id\":\"r\",\"expr\":{\"sensor\":\"a\",\"metric\":\"b\",\"op\":\"!=\",\"value\":1}}"));
    CHECK(!setRules(e, "{\"id\":\"r\",\"expr\":{\"sensor\":\"a\",\"metric\":\"b\",\"op\":\"drop\",\"value\":0}}"));
    CHECK(!setRules(e, ("{\"id\":\"r\",\"expr\":" + c + ",\"and\":" + c + "}").c_str()));    // not a list
    CHECK(!setRules(e, ("{\"id\":\"r\",\"expr\":" + c + ",\"and\":[5]}").c_str()));          // nor conditions
    g_full = true;                                     // valid, but it cannot be saved
    CHECK(!setRules(e, ("{\"id\":\"new\",\"enabled\":true,\"expr\":" + c + "}").c_str()));
    g_full = false;
    CHECK(g_file == before);
    feed(e, "in", "temperature", 31, T0);
    feed(e, "in", "temperature", 31, T0 + 60);
    CHECK_EQ(toasts(e), 1);                            // the old rule still works
    CHECK(setRules(e, ""));                            // an empty list does clear
    CHECK(!firing(e, "in", "temperature", T0 + 61));
}

static void test_all_conditions_at_once() {
    AlertEngine e; e.begin(g_fs);
    CHECK(setRules(e, "{\"id\":\"r\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"humidity\",\"op\":\">\",\"value\":70},"
                      "\"and\":[{\"sensor\":\"in\",\"metric\":\"temperature\",\"op\":\"<\",\"value\":18}]}"));
    feed(e, "out", "humidity", 80, T0);
    CHECK_EQ(toasts(e), 0);
    feed(e, "in", "temperature", 17, T0 + 30);
    AlertToast t;
    CHECK_EQ(toasts(e, &t), 1);
    CHECK(t.values.n == 2 && t.values.v[0] == 80 && t.values.v[1] == 17);
    CHECK(firing(e, "out", "humidity", T0 + 31) && firing(e, "in", "temperature", T0 + 31));
    feed(e, "out", "humidity", 60, T0 + 60);
    CHECK(!firing(e, "in", "temperature", T0 + 61));
}

static void test_a_bad_first_reading_is_not_the_slot() {
    AlertTrend t;
    for (int i = 0; i < 30; i++) t.add(1010, T0 + i * 10);
    t.add(1006, T0 + 300);                             // the glitch opens the next slot
    CHECK(t.change(10800, true) == 0.0f);
    for (int i = 1; i < 30; i++) {
        t.add(1010, T0 + 300 + i * 10);
        CHECK(t.change(10800, true) < 0.5f);           // and is averaged away in it
    }
    for (int i = 0; i < 30; i++) t.add(1004, T0 + 600 + i * 10);
    CHECK(t.change(10800, true) >= 6.0f);              // a real fall still shows
    t.add(1003, T0 + 1500);                            // one reading after a gap
    CHECK(t.change(10800, true) >= 6.0f);              // does not lose it
}

static void test_a_slow_sensor_says_it_once() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, "{\"id\":\"r\",\"enabled\":true,\"expr\":{\"sensor\":\"far\",\"metric\":\"humidity\",\"op\":\">\",\"value\":70},\"actions\":[\"toast\"]},"
                "{\"id\":\"d\",\"enabled\":true,\"expr\":{\"sensor\":\"far\",\"metric\":\"humidity\",\"op\":\">\",\"value\":70,\"duration_s\":7200},\"actions\":[\"mqtt\"]}");
    feed(e, "far", "humidity", 50, T0 - 7200);
    int n = 0;
    for (uint32_t s = 0; s < 6 * 7200; s += 60) {      // every two hours, others every minute
        if (s % 7200 == 0) feed(e, "far", "humidity", 80, T0 + s);
        feed(e, "in", "lux", 1, T0 + s);
        n += toasts(e);
    }
    CHECK_EQ(n, 1);
    JsonDocument doc;
    e.toJson(doc);
    CHECK_EQ(doc["history"].as<JsonArray>().size(), 2u);   // the one that has to last, too
    feed(e, "in", "lux", 1, T0 + 5 * 7200 + 14401);        // two of its intervals: it is gone
    CHECK(!firing(e, "far", "humidity", T0 + 5 * 7200 + 14401));
}

static void test_no_reading_is_not_news() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, "{\"id\":\"r\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"pressure\",\"op\":\"drop\",\"value\":3,\"window_s\":10800}}");
    feed(e, "out", "pressure", 1010, T0);
    feed(e, "out", "pressure", 1005, T0 + 300);
    CHECK(firing(e, "out", "pressure", T0 + 301));
    for (uint32_t s = 600; s <= 300 + ALERT_STALE_S + 300; s += 300) feed(e, "out", "pressure", NAN, T0 + s);
    feed(e, "in", "lux", 1, T0 + 300 + ALERT_STALE_S + 1);
    CHECK(!firing(e, "out", "pressure", T0 + 300 + ALERT_STALE_S + 1));
}

static void test_a_quiet_sensor_ends_the_alert() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, "{\"id\":\"r\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"humidity\",\"op\":\">\",\"value\":70}}");
    feed(e, "out", "humidity", 80, T0);
    CHECK(firing(e, "out", "humidity", T0 + 1));
    feed(e, "in", "lux", 1, T0 + ALERT_STALE_S);
    CHECK(firing(e, "out", "humidity", T0 + ALERT_STALE_S));
    // Shown so with nothing at all coming in, too.
    JsonDocument doc;
    e.toJson(doc, T0 + ALERT_STALE_S);
    CHECK(doc["rules"][0]["firing"] == true);
    e.toJson(doc, T0 + ALERT_STALE_S + 1);
    CHECK(doc["rules"][0]["firing"] == false);
    CHECK(!firing(e, "out", "humidity", T0 + ALERT_STALE_S + 1));
    feed(e, "in", "lux", 1, T0 + ALERT_STALE_S + 1);
    CHECK(!firing(e, "out", "humidity", T0 + ALERT_STALE_S + 1));
}

static void test_stamps_a_little_out_of_order() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, "{\"id\":\"r\",\"enabled\":true,\"expr\":{\"sensor\":\"a\",\"metric\":\"m\",\"op\":\">\",\"value\":1,\"duration_s\":600},"
                "\"and\":[{\"sensor\":\"b\",\"metric\":\"m\",\"op\":\">\",\"value\":1}]}");
    feed(e, "a", "m", 2, T0 + 100);
    feed(e, "b", "m", 2, T0 + 100);
    feed(e, "b", "m", 2, T0 + 40);                     // another node's clock is behind
    CHECK_EQ(toasts(e), 0);
}

// ---- the storm -------------------------------------------------------------
static const char STORM[] =
    "{\"id\":\"soon\",\"name\":\"Soon\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"pressure\",\"op\":\"drop\",\"value\":3.6,\"window_s\":10800},"
    "\"and\":[{\"sensor\":\"out\",\"metric\":\"humidity\",\"op\":\">\",\"value\":70}],\"actions\":[\"toast\"]},"
    "{\"id\":\"here\",\"name\":\"Here\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"pressure\",\"op\":\"drop\",\"value\":1.6,\"window_s\":10800},"
    "\"and\":[{\"sensor\":\"out\",\"metric\":\"humidity\",\"op\":\"rise\",\"value\":10,\"window_s\":3600},"
    "{\"sensor\":\"out\",\"metric\":\"temperature\",\"op\":\"drop\",\"value\":3,\"window_s\":3600}],\"actions\":[\"toast\"]}";

struct Said { int soon = 0, here = 0; uint32_t soonAt = 0, hereAt = 0; };

// Minute by minute: `front` is when the gust front comes, 0 for never.
static Said afternoon(AlertEngine& e, float fallPerHour, uint32_t front, uint32_t from = T0) {
    Said s;
    for (uint32_t t = 0; t < 6 * 3600; t += 60) {
        float p = 1015 - fallPerHour * (float)(t > 3600 ? t - 3600 : 0) / 3600.0f;
        float h = 74 + ((t / 60) % 3) * 0.4f, c = 27 + ((t / 60) % 4) * 0.1f;
        if (front && t >= front) {
            const float k = t - front > 1200 ? 1.0f : (float)(t - front) / 1200.0f;
            p += 2.0f * k; h += 16 * k; c -= 7 * k;    // pressure jumps, air cools
        }
        const uint32_t ts = from + t;
        feed(e, "out", "temperature", c, ts);
        feed(e, "out", "humidity",    h, ts);
        feed(e, "out", "pressure",    p, ts);
        AlertToast a;
        while (e.popToast(a)) {
            if (!strcmp(a.rule_id, "soon")) { if (!s.soon++) s.soonAt = t; }
            else                            { if (!s.here++) s.hereAt = t; }
        }
    }
    return s;
}

static void test_the_storm_pair() {
    const uint32_t front = 4 * 3600 + 1800;
    { AlertEngine e; e.begin(g_fs); CHECK(setRules(e, STORM));
      const Said s = afternoon(e, 1.5f, front);
      CHECK_EQ(s.soon, 1); CHECK_EQ(s.here, 1);
      CHECK(s.soonAt + 1800 < front);                  // a warning worth the name
      CHECK(s.hereAt > front && s.hereAt < front + 1800); }
    { AlertEngine e; e.begin(g_fs); setRules(e, STORM);
      const Said s = afternoon(e, 0.3f, 0);            // an ordinary afternoon
      CHECK_EQ(s.soon, 0); CHECK_EQ(s.here, 0); }
    { AlertEngine e; e.begin(g_fs); setRules(e, STORM);
      const Said s = afternoon(e, 0.0f, front);        // cooler and damper, no fall
      CHECK_EQ(s.here, 0); }
}

static void test_hovering_at_the_limit_says_it_once() {
    AlertEngine e; e.begin(g_fs); setRules(e, STORM);
    int n = 0;
    feed(e, "out", "humidity", 80, T0);
    feed(e, "out", "pressure", 1015, T0);
    for (int i = 1; i <= 30; i++) {
        feed(e, "out", "humidity", 80, T0 + i * 300);
        feed(e, "out", "pressure", 1015 - 3.6f + (i % 2 ? -0.1f : 0.1f), T0 + i * 300);
        n += toasts(e);
    }
    CHECK_EQ(n, 1);
}

// The history as "value", or "value*" when the rule measures something else now.
static std::string history(const AlertEngine& e) {
    JsonDocument doc;
    e.toJson(doc);
    std::string s;
    for (JsonObject h : doc["history"].as<JsonArray>())
        s += std::to_string(h["value"].as<int>()) + (h["changed"] | false ? "* " : " ");
    return s;
}
static std::string rule1(const char* metric, const char* op, const char* value) {
    return std::string("{\"id\":\"r1\",\"name\":\"R\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"metric\":\"") + metric +
           "\",\"op\":\"" + op + "\",\"value\":" + value + ",\"window_s\":3600,\"duration_s\":0},\"actions\":[\"toast\"]}";
}
static void test_a_value_keeps_to_what_it_measured() {
    AlertEngine e; e.begin(g_fs);
    CHECK(setRules(e, rule1("pm25", ">", "25").c_str()));
    feed(e, "out", "pm25", 31, T0);
    CHECK(history(e) == "31 ");
    CHECK(setRules(e, rule1("pm25", ">=", "40").c_str()));     // another limit, the same unit
    CHECK(history(e) == "31 ");
    CHECK(setRules(e, rule1("humidity", ">", "60").c_str()));  // another metric
    CHECK(history(e) == "31* ");
    feed(e, "out", "humidity", 70, T0 + 60);
    CHECK(history(e) == "31* 70 ");
    CHECK(setRules(e, rule1("humidity", "rise", "5").c_str()));  // a change, not a reading
    CHECK(history(e) == "31* 70* ");
    CHECK(g_file.find("\"changed\":true") != std::string::npos);
}

static void test_written_and_read_back() {
    AlertEngine e; e.begin(g_fs); setRules(e, STORM);
    CHECK(g_file.find("\"op\":\"drop\"") != std::string::npos);
    CHECK(g_file.find("\"window_s\":3600") != std::string::npos);
    JsonDocument d;
    e.toJson(d);
    CHECK_EQ(d["rules"].as<JsonArray>().size(), 2u);
    CHECK_EQ(d["rules"][1]["and"].as<JsonArray>().size(), 2u);
    CHECK_STREQ(d["rules"][1]["and"][0]["op"] | "", "rise");
    // Eight of the longest rules fit the body the web handler takes.
    std::string one = "{\"id\":\"aaaaaaaaaaaaaaaaaaaaaaa\",\"name\":\"" + std::string(47, 'n') + "\",\"enabled\":true,\"snooze_until\":1766500000,\"expr\":";
    const std::string c = "{\"sensor\":\"ssssssssssssssss\",\"metric\":\"mmmmmmmmmmmmmmm\",\"op\":\"drop\",\"value\":1013.25,\"window_s\":10800";
    one += c + ",\"duration_s\":86400},\"and\":[" + c + "}," + c + "}],\"actions\":[\"toast\",\"mqtt\",\"kindle\"]}";
    CHECK(one.size() * 8 + 20 < 6144);
}

static void test_what_the_kindle_shows() {
    AlertEngine e; e.begin(g_fs);
    setRules(e,
        "{\"id\":\"a\",\"name\":\"Air\",\"enabled\":true,\"actions\":[\"kindle\"],\"expr\":{\"sensor\":\"in\",\"metric\":\"iaq\",\"op\":\">\",\"value\":150}},"
        "{\"id\":\"b\",\"name\":\"Damp\",\"enabled\":true,\"actions\":[\"toast\",\"kindle\"],\"expr\":{\"sensor\":\"in\",\"metric\":\"humidity\",\"op\":\">\",\"value\":60}},"
        "{\"id\":\"c\",\"name\":\"Hot\",\"enabled\":true,\"actions\":[\"toast\"],\"expr\":{\"sensor\":\"in\",\"metric\":\"temperature\",\"op\":\">\",\"value\":30}},"
        "{\"id\":\"d\",\"name\":\"Dust\",\"enabled\":true,\"actions\":[\"kindle\"],\"expr\":{\"sensor\":\"out\",\"metric\":\"pm25\",\"op\":\">\",\"value\":50}}");
    CHECK(g_file.find("\"actions\":[\"kindle\"]") != std::string::npos);
    AlertShown s[2];
    CHECK_EQ(e.showing(T0, s, 2), 0);
    feed(e, "in", "humidity", 65, T0 + 1);
    feed(e, "in", "temperature", 35, T0 + 2);
    CHECK_EQ(e.showing(T0 + 2, s, 2), 1);        // the hot one did not ask for it
    CHECK_STREQ(s[0].name, "Damp");
    CHECK(s[0].cond.last == 65.0f);
    CHECK_EQ(toasts(e), 2);                       // "kindle" alone leaves no toast
    feed(e, "in", "iaq", 170, T0 + 5);
    feed(e, "out", "pm25", 60, T0 + 3);
    CHECK_EQ(e.showing(T0 + 5, s, 2), 3);        // newest first, however listed
    CHECK_STREQ(s[0].name, "Air");
    CHECK_STREQ(s[1].name, "Dust");
    CHECK(e.snooze("a", T0 + 100));
    CHECK_EQ(e.showing(T0 + 6, s, 2), 2);
    CHECK_STREQ(s[0].name, "Dust");
    feed(e, "out", "pm25", 10, T0 + 7);
    CHECK_EQ(e.showing(T0 + 7, s, 2), 1);
    // Every sensor quiet: nothing has come to end it, and still it is not shown.
    CHECK_EQ(e.showing(T0 + 1 + ALERT_STALE_S + 1, s, 2), 0);
}

// "No data for 30 min": raised by tick(), with nothing coming in at all.
static const char SILENT[] =
    "{\"id\":\"q\",\"name\":\"Node is silent\",\"enabled\":true,\"actions\":[\"toast\",\"kindle\"],"
    "\"expr\":{\"sensor\":\"out\",\"metric\":\"\",\"op\":\"quiet\",\"value\":30}}";

// Ticks every 100 ms' worth of loop, here every ten seconds, over (from, to].
static void run(AlertEngine& e, uint32_t from, uint32_t to) {
    for (uint32_t s = from + 10; s <= to; s += 10) e.tick(s * 1000u, T0 + s);
}

static void test_a_silent_sensor_raises_an_alert() {
    AlertEngine e; e.begin(g_fs);
    CHECK(setRules(e, SILENT));
    AlertShown s[1];
    run(e, 0, 1200);
    feed(e, "out", "humidity", 50, T0 + 1200);         // any of its readings will do
    run(e, 1200, 1200 + 1800);                         // the first ten seconds are not counted
    feed(e, "in", "humidity", 50, T0 + 3000);          // another sensor's will not
    CHECK_EQ(toasts(e), 0);
    CHECK_EQ(e.showing(T0 + 3000, s, 1), 0);
    run(e, 3000, 3010);
    AlertToast t;
    CHECK_EQ(toasts(e, &t), 1);
    CHECK(t.values.n == 1 && t.values.v[0] == 30.0f);
    run(e, 3010, 3010 + 4 * ALERT_STALE_S);            // said once, and it stays up
    feed(e, "in", "humidity", 50, T0 + 3010 + 4 * ALERT_STALE_S);
    CHECK_EQ(toasts(e), 0);
    CHECK_EQ(e.showing(T0 + 3010 + 4 * ALERT_STALE_S, s, 1), 1);
    CHECK(s[0].cond.last == 30.0f + 4 * ALERT_STALE_S / 60);
    const uint32_t back = 3010 + 4 * ALERT_STALE_S + 9;
    feed(e, "out", "temperature", 5, T0 + back);
    CHECK_EQ(e.showing(T0 + back, s, 1), 0);           // over with the first reading
    e.tick((back + 1) * 1000u, T0 + back + 1);         // a second later the count comes round:
    run(e, back + 1, back + 1791);                     // not ten seconds of silence, but one
    CHECK_EQ(toasts(e), 0);
    run(e, back + 1791, back + 1801);
    CHECK_EQ(toasts(e), 1);                            // and a second silence is news
}

static void test_silence_and_the_clocks() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, SILENT);
    for (uint32_t s = 10; s <= 7200; s += 10) e.tick(s * 1000u, s);   // no clock yet
    e.tick(7210 * 1000u, T0);
    CHECK_EQ(toasts(e), 0);                            // no reading was let in either
    run(e, 7210, 7210 + 1790);
    CHECK_EQ(toasts(e), 0);
    run(e, 7210 + 1790, 7210 + 1800);
    CHECK_EQ(toasts(e), 1);
    // millis() rolls over in the middle, and the clock is set a day on.
    AlertEngine w; w.begin(g_fs);
    const uint32_t ms = 0u - 600000u;
    w.tick(ms, T0);                                    // up for 49 days by now
    setRules(w, SILENT);
    feed(w, "out", "humidity", 50, T0);
    for (uint32_t s = 10; s <= 1800; s += 10) w.tick(ms + s * 1000u, T0 + s + (s > 900 ? 86400 : 0));
    CHECK_EQ(toasts(w), 0);
    w.tick(ms + 1810000u, T0 + 86400 + 1810);
    CHECK_EQ(toasts(w), 1);
}

static void test_silence_in_rules() {
    AlertEngine e; e.begin(g_fs);
    setRules(e, SILENT);
    CHECK(g_file.find("\"op\":\"quiet\"") != std::string::npos);
    std::string zero(SILENT); zero.replace(zero.find("30"), 2, "0");
    CHECK(!setRules(e, zero.c_str()));
    run(e, 0, 1200);
    // Another rule being added does not start the count again.
    CHECK(setRules(e, (std::string(SILENT) + "," + HOT).c_str()));
    run(e, 1200, 1810);
    CHECK_EQ(toasts(e), 1);
    CHECK(e.snooze("q", T0 + 3600));
    run(e, 1810, 3590);
    CHECK_EQ(toasts(e), 0);
    run(e, 3590, 3600);
    CHECK_EQ(toasts(e), 1);                            // still silent when the snooze ends
    // Switched off and on again, it counts from zero.
    std::string off(SILENT); off.replace(off.find("true"), 4, "false");
    CHECK(setRules(e, off.c_str()));
    run(e, 3600, 7200);
    CHECK(setRules(e, SILENT));
    run(e, 7200, 9000);
    CHECK_EQ(toasts(e), 0);
    run(e, 9000, 9010);
    CHECK_EQ(toasts(e), 1);
    // With a reading's condition beside it, whichever comes last raises it.
    AlertEngine b; b.begin(g_fs);
    setRules(b, "{\"id\":\"q\",\"enabled\":true,\"expr\":{\"sensor\":\"out\",\"op\":\"quiet\",\"value\":1},"
                "\"and\":[{\"sensor\":\"in\",\"metric\":\"temperature\",\"op\":\"<\",\"value\":5}]}");
    run(b, 0, 120);
    CHECK_EQ(toasts(b), 0);
    feed(b, "in", "temperature", 3, T0 + 120);
    CHECK_EQ(toasts(b), 1);
}

int main() {
    RUN(test_trend_measures_from_the_extreme);
    RUN(test_trend_forgets_and_survives_gaps);
    RUN(test_trend_is_a_mean);
    RUN(test_a_plain_rule_is_as_it_was);
    RUN(test_other_rules_keep_their_state);
    RUN(test_what_cannot_be_taken_changes_nothing);
    RUN(test_all_conditions_at_once);
    RUN(test_a_bad_first_reading_is_not_the_slot);
    RUN(test_a_slow_sensor_says_it_once);
    RUN(test_no_reading_is_not_news);
    RUN(test_a_quiet_sensor_ends_the_alert);
    RUN(test_stamps_a_little_out_of_order);
    RUN(test_the_storm_pair);
    RUN(test_hovering_at_the_limit_says_it_once);
    RUN(test_written_and_read_back);
    RUN(test_a_value_keeps_to_what_it_measured);
    RUN(test_what_the_kindle_shows);
    RUN(test_a_silent_sensor_raises_an_alert);
    RUN(test_silence_and_the_clocks);
    RUN(test_silence_in_rules);
    return SUMMARY();
}
