// ============================================================================
// src/web/PlatformConfigCheck.h — what /save_platform refuses to put in place
// of /platform_config.json
//
// Only what would leave the device without its configuration: a document that
// is not an object, one with neither a mode nor a sensor list (a page that
// failed to load and posted an empty object), and a mode this firmware does
// not know, which it would run as "legacy" and go to sleep. A document with a
// mode and no sensors is what the first-run wizard writes, so it is allowed.
// ============================================================================
#pragma once

#include <ArduinoJson.h>
#include <string.h>

/// nullptr when `doc` may be saved, else the reason in a few plain words.
inline const char* platformConfigProblem(JsonVariantConst doc) {
    if (!doc.is<JsonObjectConst>()) return "not a configuration, not saved";
    const JsonVariantConst mode    = doc["mode"];
    const JsonVariantConst sensors = doc["sensors"];
    if (mode.isNull() && sensors.isNull()) return "empty configuration, not saved";
    if (!mode.isNull()) {
        const char* m = mode.as<const char*>();
        if (!m || (strcmp(m, "legacy") != 0 && strcmp(m, "hybrid") != 0 &&
                   strcmp(m, "continuous") != 0))
            return "unknown mode, not saved";
    }
    if (!sensors.isNull() && !sensors.is<JsonArrayConst>())
        return "sensors is not a list, not saved";
    return nullptr;
}
