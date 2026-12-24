#include "WiFiManager.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
#include "../core/Globals.h"
#include "ConfigManager.h"
#include "RtcManager.h"                 // currentPosixTz
#include "../pipeline/DataPipeline.h"   // rtcMutex
#include "../utils/MutexGuard.h"
#include "../utils/WifiTxPower.h"
#include "../utils/WifiRetry.h"
#include "../core/EventLog.h"         // eventLogPrintf
#include "../core/BoardProfiles.h"   // g_boardProfile ids
#include <WiFi.h>
#include <DNSServer.h>            // Captive portal — Pass 5 5.5 phase 2
#include <time.h>
#include <esp_sntp.h>

// Captive-portal DNS responder.  Bound to UDP/53 with a wildcard "*" rule
// that resolves every query to the soft-AP IP, so a phone's captive-portal
// probe (Apple `captive.apple.com`, Android `connectivitycheck.gstatic.com`,
// Windows `www.msftconnecttest.com`, …) lands on us regardless of host.
// The probe URL handlers in WebServer.cpp turn each into an HTTP redirect
// to "/" so the OS shows its captive-portal banner.
static DNSServer s_dnsServer;
static bool      s_dnsRunning = false;

// ============================================================================
// safeWiFiShutdown – КЛЮЧОВА ПОПРАВКА за проблема с рестарта
//
// Проблемът: ESP.restart() не почиства WiFi hardware state.
// При следващ boot earlyGPIO snapshot вижда WiFi пина HIGH (ако е бил активен),
// или onlineLoggerMode/apModeTriggered се задава грешно.
//
// Решение: преди всеки рестарт:
//   1. Спираме async web server tasks (те се спират автоматично при WiFi stop)
//   2. WiFi.scanDelete() – почиства незавършени scan
//   3. WiFi.disconnect(true) – disconnect + изчистване на credentials от RAM
//   4. WiFi.softAPdisconnect(true) – спира AP
//   5. WiFi.mode(WIFI_OFF) – изключва радиото напълно
//   6. delay(200) – дава време на радио стека да се изчисти
//
// Резултат: след рестарт GPIO пиновете са в чисто pull-down/pull-up
//           и earlyGPIO snapshot чете само реалния физически бутон.
// ============================================================================
void safeWiFiShutdown() {
    Log.println("WiFi: Safe shutdown before restart...");

    // Stop captive-portal DNS first so no in-flight UDP packet trips up
    // the radio teardown below.
    if (s_dnsRunning) {
        s_dnsServer.stop();
        s_dnsRunning = false;
    }

    // Изчисти незавършен WiFi scan (оставен от /wifi_scan_start endpoint)
    WiFi.scanDelete();

    // Disconnect от AP/Client, изчисти запазените credentials в RAM
    WiFi.disconnect(true /* wifioff: also power the radio down */);
    delay(50);

    // Спри SoftAP ако е активен
    WiFi.softAPdisconnect(true);
    delay(50);

    // Изключи WiFi радиото напълно
    // ВАЖНО: това е единственото сигурно средство срещу "phantom WiFi pin"
    WiFi.mode(WIFI_OFF);
    delay(200);   // Дай на радио стека да се flush-не

    Log.println("WiFi: Radio OFF, safe to restart.");
}

uint8_t applyWifiTxPower() {
    const bool low = g_boardProfile &&
                     (g_boardProfile->id == BOARD_LOLIN_C3_PICO ||
                      g_boardProfile->id == BOARD_SUPERMINI_C3);
    const uint8_t q = wifiTxPowerFor(config.network.txPower, low);
    if (!WiFi.setTxPower((wifi_power_t)q))
        Log.printf("WiFi: could not set TX power %u.%u dBm\n", q / 4, (q % 4) * 25);
    return q;
}

std::atomic<bool> g_wifiTestRunning{false};

// Starts connecting to the configured network in whatever mode the radio is
// in. Does not wait.
static void beginConfiguredWifi() {
    if (config.network.useStaticIP) {
        IPAddress ip(config.network.staticIP[0], config.network.staticIP[1],
                     config.network.staticIP[2], config.network.staticIP[3]);
        IPAddress gw(config.network.gateway[0], config.network.gateway[1],
                     config.network.gateway[2], config.network.gateway[3]);
        IPAddress sn(config.network.subnet[0],  config.network.subnet[1],
                     config.network.subnet[2],  config.network.subnet[3]);
        IPAddress dns(config.network.dns[0],    config.network.dns[1],
                      config.network.dns[2],    config.network.dns[3]);
        WiFi.config(ip, gw, sn, dns);
    }

    WiFi.begin(config.network.clientSSID, config.network.clientPassword);
    // Right after begin(), before the burst of connecting: see WifiTxPower.h.
    applyWifiTxPower();
}

static bool haveConfiguredWifi() {
    return config.network.wifiMode == WIFIMODE_CLIENT &&
           config.network.clientSSID[0] != '\0';
}

bool connectToWiFi() {
    if (!haveConfiguredWifi()) return false;

    DBGF("WiFi: Connecting to %s...\n", config.network.clientSSID);
    WiFi.mode(WIFI_STA);
    beginConfiguredWifi();

    unsigned long start = millis();
    unsigned long lastDot = 0;
    while (WiFi.status() != WL_CONNECTED &&
           millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
        delay(100);
        yield();  // Cooperative scheduling (task not registered with ESP-IDF TWDT)
        if (millis() - lastDot >= 250) { Log.print("."); lastDot = millis(); }
    }

    if (WiFi.status() == WL_CONNECTED) {
        wifiConnectedAsClient = true;
        strlcpy(connectedSSID, config.network.clientSSID, sizeof(connectedSSID));
        Log.printf("\nWiFi connected: %s\n", WiFi.localIP().toString().c_str());
        return true;
    }

    Log.println("\nWiFi connection failed");
    return false;
}

void startAPMode() {
    String apName = strlen(config.network.apSSID) > 0
                    ? config.network.apSSID
                    : config.deviceName;

    DBGF("WiFi: Starting AP '%s'\n", apName.c_str());
    WiFi.mode(WIFI_AP);

    IPAddress apIP    (config.network.apIP[0],      config.network.apIP[1],
                       config.network.apIP[2],      config.network.apIP[3]);
    IPAddress apGW    (config.network.apGateway[0], config.network.apGateway[1],
                       config.network.apGateway[2], config.network.apGateway[3]);
    IPAddress apSubnet(config.network.apSubnet[0],  config.network.apSubnet[1],
                       config.network.apSubnet[2],  config.network.apSubnet[3]);
    WiFi.softAPConfig(apIP, apGW, apSubnet);
    WiFi.softAP(apName.c_str(), config.network.apPassword);
    applyWifiTxPower();

    // Use the locally-configured `apIP` instead of WiFi.softAPIP() for the
    // same reason as the DNS bind below — softAPIP() can transiently return
    // 0.0.0.0 right after softAP() while the netif finishes coming up
    // (gemini review PR #48).
    wifiConnectedAsClient = false;
    DBGF("WiFi: AP IP: %s\n", apIP.toString().c_str());

    // Start the captive-portal DNS responder.  TTL=60s keeps phones from
    // hammering us with re-queries; wildcard "*" matches every label so a
    // probe to captive.apple.com resolves to the AP IP just like any other
    // hostname.  Non-blocking — main loop must call tickCaptivePortalDNS().
    if (s_dnsRunning) {
        s_dnsServer.stop();
        s_dnsRunning = false;
    }
    s_dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
    s_dnsServer.setTTL(60);
    // Use the locally-configured `apIP` rather than WiFi.softAPIP() — the
    // latter can transiently return 0.0.0.0 right after softAP() while the
    // netif finishes coming up (gemini review PR #48).
    if (s_dnsServer.start(53, "*", apIP)) {
        s_dnsRunning = true;
        DBGLN("WiFi: captive-portal DNS responder started");
    } else {
        DBGLN("WiFi: captive-portal DNS bind failed (port 53 in use?)");
    }
}

void wifiReconnectConfigured() {
    if (!wifiConnectedAsClient || !haveConfiguredWifi()) return;
    beginConfiguredWifi();
}

// The AP was started only because the configured network did not answer at
// boot. See WifiRetry.h for when it is tried again.
void tickWifiFallback(uint32_t nowMs) {
    static WifiRetry s_retry;
    if (!wifiFallbackToAP || !haveConfiguredWifi()) return;
    switch (s_retry.step(nowMs, WiFi.softAPgetStationNum(),
                         WiFi.status() == WL_CONNECTED, g_wifiTestRunning.load())) {
        case WifiRetry::NONE:
            break;
        case WifiRetry::TRY:
            Log.printf("WiFi: trying %s again\n", config.network.clientSSID);
            WiFi.mode(WIFI_AP_STA);
            beginConfiguredWifi();
            break;
        case WifiRetry::GIVE_UP:
            Log.println("WiFi: still not reachable, staying on the access point");
            WiFi.disconnect(false, false);
            WiFi.mode(WIFI_AP);
            break;
        case WifiRetry::SWITCH: {
            if (s_dnsRunning) {
                s_dnsServer.stop();
                s_dnsRunning = false;
            }
            WiFi.mode(WIFI_STA);   // keeps the station link, ends the AP
            strlcpy(connectedSSID, config.network.clientSSID, sizeof(connectedSSID));
            wifiConnectedAsClient = true;
            wifiFallbackToAP      = false;
            g_pendingNtpSync      = 1;
            Log.printf("WiFi connected: %s, access point off\n",
                       WiFi.localIP().toString().c_str());
            eventLogPrintf("boot#%u  wifi back after %lus on the access point",
                           (unsigned)bootCount, (unsigned long)(nowMs / 1000UL));
            break;
        }
    }
}

void tickCaptivePortalDNS() {
    if (s_dnsRunning) s_dnsServer.processNextRequest();
}

bool syncTimeFromNTP() {
    // wifiConnectedAsClient is sticky (only cleared when we fall back to AP),
    // so also check the live link: a bare STA drop leaves the flag true while
    // WiFi.status() is disconnected. Without this, the 10 s wait loop below
    // would block the main loop every retry while the link is actually down.
    if (!wifiConnectedAsClient || WiFi.status() != WL_CONNECTED) {
        DBGLN("NTP: No WiFi"); return false;
    }

    // A blank/garbage server (e.g. left empty by a config migration) makes
    // configTime() a no-op, so the sync silently times out even on a fully
    // connected client with internet. Fall back to the build default.
    const char* ntp = config.network.ntpServer[0] ? config.network.ntpServer
                                                   : DEFAULT_NTP_SERVER;
    // The zone travels as a full TZ string so the daylight-saving rule
    // survives the sync; configTime()'s two offsets could only say "DST on"
    // under the C library's default (US) dates.
    char tz[48];
    currentPosixTz(tz, sizeof(tz));
    // Wait for the server's answer, not for a plausible clock: with a clock
    // already set (every sync but the first) that was true at once, and
    // "Sync time" reported success with the internet down.
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    configTzTime(tz, ntp);

    bool answered = false;
    for (int retry = 0; retry < 20 && !answered; retry++) {
        delay(500);
        // Reading COMPLETED also resets it, so it is read once per turn.
        answered = sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED;
    }
    const time_t now = time(nullptr);
    struct tm ti = {0};
    gmtime_r(&now, &ti);
    if (!answered || ti.tm_year < (2020 - 1900)) { DBGLN("NTP: Failed"); return false; }

    if (Rtc) {
        // One writer on the three-wire bus at a time: the pipeline tasks read
        // it for their timestamps and the web worker for /api/status.
        MutexGuard rg(rtcMutex, pdMS_TO_TICKS(1000));
        if (rtcMutex && !rg.isLocked()) {
            DBGLN("NTP: system clock set, but the RTC bus was busy — not written");
        } else {
            Rtc->SetIsWriteProtected(false);
            Rtc->SetIsRunning(true);
            RtcDateTime dt(ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday,
                            ti.tm_hour, ti.tm_min, ti.tm_sec);
            Rtc->SetDateTime(dt);
            Rtc->SetIsWriteProtected(true);
            DBGF("NTP: RTC set to %04d-%02d-%02d %02d:%02d:%02d\n",
                 dt.Year(), dt.Month(), dt.Day(), dt.Hour(), dt.Minute(), dt.Second());
        }
    }
    return true;
}
