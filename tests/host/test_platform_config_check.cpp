// src/web/PlatformConfigCheck.h: what /save_platform refuses.
#include "check.h"
#include <ArduinoJson.h>
#include "src/web/PlatformConfigCheck.h"

// Whole and through the filter /save_platform reads with: the same answer.
static bool ok(const char* json) {
    JsonDocument doc, filter, part;
    platformConfigFilter(filter);
    if (deserializeJson(doc, json)) return false;
    if (deserializeJson(part, json, DeserializationOption::Filter(filter))) return false;
    const bool whole = platformConfigProblem(doc) == nullptr;
    CHECK_EQ(platformConfigProblem(part) == nullptr, whole);
    return whole;
}

static void test_real_documents_pass() {
    CHECK(ok(R"({"mode":"continuous","sensors":[{"id":"a"}],"export":{}})"));
    CHECK(ok(R"({"mode":"legacy"})"));          // the first-run wizard
    CHECK(ok(R"({"mode":"hybrid","sensors":[]})"));
    CHECK(ok(R"({"sensors":[]})"));
}

static void test_what_would_lose_the_config_is_refused() {
    CHECK(!ok("{}"));
    CHECK(!ok("[]"));
    CHECK(!ok("null"));
    CHECK(!ok(R"("text")"));
    CHECK(!ok(R"({"export":{}})"));
    CHECK(!ok(R"({"mode":"Continuous"})"));
    CHECK(!ok(R"({"mode":1,"sensors":[]})"));
    CHECK(!ok(R"({"mode":"continuous","sensors":{}})"));
    CHECK(!ok(R"({"mode":"continuous","sensors":5})"));
    CHECK(!ok(R"({"mode":"continuous","sensors":"x"})"));
    CHECK(!ok(R"({"mode":"continuous","sensors":null})"));
}

int main() {
    RUN(test_real_documents_pass);
    RUN(test_what_would_lose_the_config_is_refused);
    return SUMMARY();
}
