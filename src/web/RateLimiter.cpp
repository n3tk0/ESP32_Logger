#include "RateLimiter.h"
#include <ESPAsyncWebServer.h>

RateLimiter::Bucket RateLimiter::_bucket[2] = {{MAX_TOKENS, 0}, {MAX_TOKENS, 0}};

bool rateLimit429(AsyncWebServerRequest* req, RateLane lane) {
    if (RateLimiter::allow(lane)) return false;
    // Tell the client when it can retry; REFILL_MS is in milliseconds, so
    // the best we can promise at 1-sec resolution is "in a second".
    AsyncWebServerResponse* resp = req->beginResponse(
        429, "application/json",
        "{\"ok\":false,\"error\":\"rate_limited\"}");
    resp->addHeader("Retry-After", "1");
    req->send(resp);
    return true;
}
