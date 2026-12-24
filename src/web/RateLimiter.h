#pragma once
#include <Arduino.h>

class AsyncWebServerRequest;

// ============================================================================
// RateLimiter — global token-bucket for mutating HTTP handlers (Pass 7).
//
// Protects flash + task queues from an authenticated-but-runaway client (or
// a bug in the UI) hammering /save_* / /api/modules/:id writes.  Global
// buckets, not per-IP — single process, tiny device.
//
// Usage at the top of a mutating handler:
//     if (rateLimit429(req)) return;
// ============================================================================

// Two buckets. The nodes' POSTs have their own: sharing the browser's, a
// person saving settings could have a node's POST refused, which the node
// counts as a failure — towards searching for a collector that had not moved
// and towards rolling back a network change that worked.
enum class RateLane : uint8_t { Web, Nodes };

class RateLimiter {
public:
    static constexpr uint32_t REFILL_MS  = 200;    // +1 token every 200 ms
    static constexpr uint32_t MAX_TOKENS = 20;     // 20-request burst

    /// Takes a token. For a handler that writes its own answer; the others use
    /// rateLimit429().
    static bool allow(RateLane lane = RateLane::Web) {
        Bucket&  b   = _bucket[(uint8_t)lane];
        uint32_t now = millis();
        uint32_t elapsed = now - b.lastRefill;
        if (elapsed >= REFILL_MS) {
            uint32_t add = elapsed / REFILL_MS;
            b.tokens = (b.tokens + add > MAX_TOKENS) ? MAX_TOKENS : (b.tokens + add);
            b.lastRefill += add * REFILL_MS;
        }
        if (b.tokens == 0) return false;
        b.tokens--;
        return true;
    }

private:
    struct Bucket {
        uint32_t tokens;
        uint32_t lastRefill;
    };
    // Defined in RateLimiter.cpp: arduino-esp32 defaults to C++14, which has
    // no `static inline` members.
    static Bucket _bucket[2];
};

// Sends a 429 response and returns true if over budget (caller should return
// immediately).  Defined in RateLimiter.cpp so callers don't have to pull in
// ESPAsyncWebServer here.
bool rateLimit429(AsyncWebServerRequest* req, RateLane lane = RateLane::Web);
