// src/web/PlatformConfigCheck.h: what /save_platform refuses.
#include "check.h"
#include <ArduinoJson.h>
#include "src/web/PlatformConfigCheck.h"

static bool ok(const char* json) {
    JsonDocument doc;
    if (deserializeJson(doc, json)) return false;
    return platformConfigProblem(doc) == nullptr;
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
}

int main() {
    RUN(test_real_documents_pass);
    RUN(test_what_would_lose_the_config_is_refused);
    return SUMMARY();
}
