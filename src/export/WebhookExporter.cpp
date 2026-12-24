#include "WebhookExporter.h"
#include "UrlMask.h"       // the URL in log lines: host only
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

// After an attempt that did not get through.
static constexpr uint32_t WEBHOOK_RETRY_MS = 60000;

bool WebhookExporter::init(JsonObjectConst cfg) {
    _enabled    = cfg["enabled"]     | false;
    if (!_enabled) return true;

    strncpy(_url, cfg["url"] | "", sizeof(_url) - 1);
    _cooldownMs = cfg["cooldown_ms"] | 60000;
    _ruleCount  = 0;

    JsonArrayConst rules = cfg["rules"].as<JsonArrayConst>();
    for (JsonObjectConst r : rules) {
        if (_ruleCount >= MAX_RULES) break;
        Rule& rule = _rules[_ruleCount];
        strncpy(rule.sensorId, r["sensor_id"] | "", sizeof(rule.sensorId) - 1);
        strncpy(rule.metric,   r["metric"]     | "", sizeof(rule.metric)   - 1);
        rule.threshold   = r["threshold"] | 0.0f;
        const char* cond = r["condition"] | "above";
        rule.above       = (strcmp(cond, "above") == 0);
        rule.lastFiredMs = 0;
        rule.waitMs      = 0;
        if (rule.sensorId[0] && rule.metric[0]) _ruleCount++;
    }

    Log.printf("[Webhook] url=%.*s%s rules=%d cooldown=%ums\n",
                  urlHostLen(_url), _url, urlRestMark(_url), _ruleCount, _cooldownMs);
    return true;
}

bool WebhookExporter::_fireRule(const Rule& rule, float value, uint32_t ts) {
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

    char body[256];
    snprintf(body, sizeof(body),
             "{\"event\":\"threshold_breach\","
             "\"sensor_id\":\"%s\",\"metric\":\"%s\","
             "\"value\":%.6g,\"threshold\":%.6g,"
             "\"condition\":\"%s\",\"ts\":%lu}",
             rule.sensorId, rule.metric,
             value, rule.threshold,
             rule.above ? "above" : "below",
             (unsigned long)ts);

    int code = http.POST(body);
    http.end();

    if (code > 0 && code < 300) {
        Log.printf("[Webhook] Fired: %s/%s=%.3g threshold=%.3g code=%d\n",
                      rule.sensorId, rule.metric, value, rule.threshold, code);
        return true;
    }
    Log.printf("[Webhook] Fire failed: code=%d\n", code);
    return false;
}

bool WebhookExporter::send(const SensorReading* readings, size_t count) {
    if (!_enabled || _ruleCount == 0 || count == 0) return true;
    for (size_t i = 0; i < count; i++) {
        const SensorReading& rd = readings[i];
        for (int j = 0; j < _ruleCount; j++) {
            Rule& rule = _rules[j];
            if (strcmp(rd.sensorId, rule.sensorId) != 0) continue;
            if (strcmp(rd.metric,   rule.metric)   != 0) continue;

            bool breach = rule.above ? (rd.value > rule.threshold)
                                     : (rd.value < rule.threshold);
            if (!breach) continue;

            // Respect cooldown
            if (rule.lastFiredMs != 0 && (millis() - rule.lastFiredMs) < rule.waitMs) continue;

            // The cooldown runs from the attempt, not from a success: with
            // the server down, every reading over the threshold used to block
            // here for a full timeout, and the other exporters with it. A
            // failed one is tried again after a minute at most.
            const bool fired = _fireRule(rule, rd.value, rd.timestamp);
            rule.lastFiredMs = millis();
            if (!rule.lastFiredMs) rule.lastFiredMs = 1;
            rule.waitMs = fired || _cooldownMs < WEBHOOK_RETRY_MS ? _cooldownMs : WEBHOOK_RETRY_MS;
        }
    }
    return true;  // webhook failures don't block other exporters
}
