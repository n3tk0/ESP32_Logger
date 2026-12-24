// ============================================================================
// src/utils/WifiRetry.h — when a Collector that fell back to its own AP tries
// the configured network again
//
// A router that starts slower than the Collector (both back after a power
// cut) made the boot connect fail, and the Collector then stayed an access
// point until somebody restarted it: no exports, no clock, no page on the LAN.
//
// Now it tries again every few minutes, only while nobody is connected to its
// AP: a connect attempt moves the radio to the router's channel and would drop
// a phone that is just filling in the network form. The decisions are here,
// without any WiFi call, so a host test can drive them; WiFiManager.cpp does
// what they say.
// ============================================================================
#pragma once

#include <stdint.h>

constexpr uint32_t WIFI_RETRY_EVERY_MS   = 3UL * 60000UL;   // AP time between attempts
constexpr uint32_t WIFI_RETRY_CONNECT_MS = 20000UL;         // one attempt

class WifiRetry {
public:
    enum Action : uint8_t {
        NONE,      // nothing to do
        TRY,       // start connecting, keep the AP up
        GIVE_UP,   // this attempt failed: back to the AP alone
        SWITCH     // connected: drop the AP, run as a client
    };

    /// Call often. `stations`: clients on the AP. `linkUp`: associated and
    /// with an address. `busy`: the radio is in use for something else (the
    /// WiFi test on the network page).
    Action step(uint32_t now, int stations, bool linkUp, bool busy) {
        if (_trying) {
            // The WiFi test took the radio over: a link now is the tested
            // network's, and ending the attempt would end the test.
            if (busy) { _trying = false; _waiting = false; return NONE; }
            if (linkUp) { _trying = false; _waiting = false; return SWITCH; }
            if (stations > 0 || now - _since >= WIFI_RETRY_CONNECT_MS) {
                _trying = false;
                _since  = now;
                return GIVE_UP;
            }
            return NONE;
        }
        if (!_waiting || stations > 0 || busy) {   // the wait starts over
            _waiting = true;
            _since   = now;
            return NONE;
        }
        if (now - _since < WIFI_RETRY_EVERY_MS) return NONE;
        _trying = true;
        _since  = now;
        return TRY;
    }

    bool trying() const { return _trying; }

private:
    uint32_t _since   = 0;
    bool     _waiting = false;
    bool     _trying  = false;
};
