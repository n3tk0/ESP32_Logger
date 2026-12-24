#include "HttpExporter.h"
#include "UrlMask.h"       // the URL in log lines: host only
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
#include "Throttle.h"      // parseRetryAfterS
#include <new>            // std::nothrow
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <string.h>        // strcasecmp/strlen for the method below

static bool _isValidHeaderName(const char* s) {
    if (!s || !*s) return false;
    for (const char* p = s; *p; p++) {
        char c = *p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

static bool _isValidHeaderValue(const char* s) {
    if (!s) return false;
    for (const char* p = s; *p; p++) {
        if (*p == '\r' || *p == '\n') return false;
    }
    return true;
}

bool HttpExporter::init(JsonObjectConst cfg) {
    _enabled = cfg["enabled"] | false;
    if (!_enabled) return true;

    strncpy(_url,    cfg["url"]    | "", sizeof(_url)-1);
    strncpy(_method, cfg["method"] | "POST", sizeof(_method)-1);

    _hdrCount = 0;
    JsonObjectConst headers = cfg["headers"].as<JsonObjectConst>();
    if (!headers.isNull()) {
        for (auto kv : headers) {
            if (_hdrCount >= 4) break;
            const char* k = kv.key().c_str();
            const char* v = kv.value().as<const char*>() ?: "";
            if (!_isValidHeaderName(k) || !_isValidHeaderValue(v)) {
                Log.printf("[HTTP] rejected header '%s': invalid name or CRLF in value\n", k);
                continue;
            }
            strncpy(_hdrKeys[_hdrCount], k, sizeof(_hdrKeys[0])-1);
            _hdrKeys[_hdrCount][sizeof(_hdrKeys[0])-1] = '\0';
            strncpy(_hdrVals[_hdrCount], v, sizeof(_hdrVals[0])-1);
            _hdrVals[_hdrCount][sizeof(_hdrVals[0])-1] = '\0';
            _hdrCount++;
        }
    }

    Log.printf("[HTTP] url=%.*s%s method=%s\n", urlHostLen(_url), _url, urlRestMark(_url), _method);
    return true;
}

bool HttpExporter::send(const SensorReading* readings, size_t count) {
    if (!_enabled || count == 0 || _url[0] == '\0') return true;
    if (WiFi.status() != WL_CONNECTED) return false;

    // Build JSON array body.
    // Worst-case per reading = 63B fixed template + ts(10) + sensorId(16) +
    // sensorType(11) + metric(15) + value(~12 for %.6g) + unit(11) +
    // quality(3) = ~139B. Budget 160B/reading gives margin, plus 32B for the
    // "[" / "]" framing and NUL. (Verified: tests/host/test_httpexporter_bufsize.cpp.)
    static const size_t BYTES_PER_READING = 160;
    size_t bodyLen = count * BYTES_PER_READING + 32;
    // nothrow: the check below is only a check under -fno-exceptions, which
    // is how this firmware builds. A plain new[] that cannot allocate
    // aborts the device instead of returning null, so an export during a
    // heap squeeze became a reboot rather than a skipped batch. MqttExporter
    // says "like everything else in this tree" about its own nothrow
    // allocation; these two were the exceptions it did not know about.
    char*  body    = new (std::nothrow) char[bodyLen];
    if (!body) return false;

    // Overflow-proof append helper: after each snprintf, clamp on error or when
    // the result would not fit the remaining space, so pos never exceeds bodyLen.
    // Returns false when the append had to be truncated.
    size_t pos = 0;
    auto appendOk = [&](int written) -> bool {
        size_t remaining = bodyLen - pos;
        if (written < 0 || (size_t)written >= remaining) {
            body[bodyLen - 1] = '\0';   // keep buffer NUL-terminated
            return false;
        }
        pos += written;
        return true;
    };

    bool full = appendOk(snprintf(body + pos, bodyLen - pos, "["));
    for (size_t i = 0; full && i < count; i++) {
        const SensorReading& r = readings[i];
        if (i > 0) {
            full = appendOk(snprintf(body + pos, bodyLen - pos, ","));
            if (!full) break;
        }
        full = appendOk(snprintf(body + pos, bodyLen - pos,
            "{\"ts\":%lu,\"id\":\"%s\",\"sensor\":\"%s\","
            "\"metric\":\"%s\",\"value\":%.6g,\"unit\":\"%s\",\"q\":%u}",
            (unsigned long)r.timestamp, r.sensorId, r.sensorType,
            r.metric, r.value, r.unit, (unsigned)r.quality));
    }
    if (full) appendOk(snprintf(body + pos, bodyLen - pos, "]"));

    HTTPClient http;
    bool isHttps = strncmp(_url, "https://", 8) == 0;
    WiFiClientSecure secureClient;
    if (isHttps) {
        // R15: no CA store bundled — setInsecure() until 19.x rollout
        //       adds opt-in cert pinning in a follow-up phase
        secureClient.setInsecure();
        http.begin(secureClient, _url);
    } else {
        http.begin(_url);
    }
    http.addHeader("Content-Type", "application/json");
    for (int i = 0; i < _hdrCount; i++) {
        http.addHeader(_hdrKeys[i], _hdrVals[i]);
    }

    // THE CONFIGURED METHOD, which this read, logged and then ignored: every
    // request went out as POST, so a webhook or API expecting PUT or PATCH got
    // a verb it may well refuse, and the setting looked like it worked.
    // Anything else falls back to POST rather than sending a verb the peer is
    // unlikely to accept — and says so once, where the config is wrong.
    const char* verb = "POST";
    if      (strcasecmp(_method, "PUT")   == 0) verb = "PUT";
    else if (strcasecmp(_method, "PATCH") == 0) verb = "PATCH";
    else if (_method[0] && strcasecmp(_method, "POST") != 0) {
        Log.printf("[HTTP] method '%s' not supported — sending POST\n", _method);
    }
    const char* headers[] = {"Retry-After"};   // collectHeaders copies them
    http.collectHeaders(headers, 1);

    int code = http.sendRequest(verb, (uint8_t*)body, strlen(body));
    bool ok  = (code >= 200 && code < 300);
    if (code == 429) {
        // Rate-limited: ExportManager waits instead of retrying (Throttle.h).
        _throttled   = true;
        _retryAfterS = parseRetryAfterS(http.header("Retry-After").c_str());
        Log.printf("[HTTP] %s rate-limited (429) retry-after=%lus\n", verb,
                   (unsigned long)_retryAfterS);
    } else if (code >= 400 && code < 500 && code != 408) {
        // Refused, not lost: a wrong address or token, or data the server
        // does not take. The same request gets the same answer, so it is
        // neither retried nor spooled in front of every later batch.
        Log.printf("[HTTP] %s rejected code=%d - batch dropped\n", verb, code);
        ok = true;
    } else if (!ok) {
        Log.printf("[HTTP] %s failed, code=%d\n", verb, code);
    } else {
        Log.printf("[HTTP] sent to %.*s%s\n", urlHostLen(_url), _url, urlRestMark(_url));
    }
    http.end();
    delete[] body;
    return ok;
}
