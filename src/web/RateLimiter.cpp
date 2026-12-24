#include "RateLimiter.h"
#include <ESPAsyncWebServer.h>

static RateLimiter s_lane[2];

bool rateLimit429(AsyncWebServerRequest* req, RateLane lane) {
    if (s_lane[(uint8_t)lane].allow()) return false;
    // Tell the client when it can retry; REFILL_MS is in milliseconds, so
    // the best we can promise at 1-sec resolution is "in a second".
    AsyncWebServerResponse* resp = req->beginResponse(
        429, "application/json",
        "{\"ok\":false,\"error\":\"rate_limited\"}");
    resp->addHeader("Retry-After", "1");
    req->send(resp);
    return true;
}
