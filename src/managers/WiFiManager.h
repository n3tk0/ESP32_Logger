#pragma once
#include <Arduino.h>
#include <atomic>

bool connectToWiFi();
void startAPMode();

// Starts connecting to the configured network again, for a Collector that
// runs as a client. Does not wait.
void wifiReconnectConfigured();

// While the AP is up only because the configured network did not answer at
// boot: tries it again now and then, and switches to it when it does
// (utils/WifiRetry.h). Call from loop().
void tickWifiFallback(uint32_t nowMs);

// The network page's WiFi test holds the radio (ApiHandlers.cpp).
extern std::atomic<bool> g_wifiTestRunning;

// Sets the radio's transmit power from config.network.txPower (0 = the
// board's default, utils/WifiTxPower.h). Needs the radio on: call after
// WiFi.mode(). Returns the power set, in quarter-dBm.
uint8_t applyWifiTxPower();

/**
 * Правилно спира WiFi преди рестарт:
 *  1. Изчаква активни трансфери
 *  2. Disconnects / stops softAP
 *  3. Поставя WiFi в режим WIFI_OFF
 *  4. Кратък delay за flush на радио стека
 */
void safeWiFiShutdown();

bool syncTimeFromNTP();

// Pass 5 5.5 phase 2 — captive-portal DNS responder.
//
// startAPMode() spins up a wildcard DNS responder bound to the AP IP so
// any phone joining the WaterLogger AP gets its OS-level captive-portal
// probe redirected to the SPA, prompting the OS to auto-open it.  The
// responder is non-blocking: tickCaptivePortalDNS() must be called from
// the main loop so DNS queries actually get serviced.
void tickCaptivePortalDNS();
