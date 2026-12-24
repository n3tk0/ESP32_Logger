#include "KindleSlotStore.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)

#ifdef FEATURE_KINDLE_DASHBOARD

#include <Arduino.h>
#include <ArduinoJson.h>
#include <memory>
#include <new>

#include "../pipeline/DataPipeline.h"   // fsMutex
#include "../utils/MutexGuard.h"
#include "../utils/JsonIO.h"
#include "../utils/JsonCopy.h"   // jsonCopy

static KindleZones s_zones;
static bool s_pending    = false;   // kdSlotsPending()
static bool s_configured = false;   // kdSlotsConfigured()

const KindleZones& kdSlots() { return s_zones; }

static portMUX_TYPE s_zonesMux = portMUX_INITIALIZER_UNLOCKED;

void kdSlotsSet(const KindleZones& zones) {
    portENTER_CRITICAL(&s_zonesMux);
    s_zones = zones;
    portEXIT_CRITICAL(&s_zonesMux);
}

bool kdSlotFor(int zone, const char* sensorId, KindleSlot& out) {
    portENTER_CRITICAL(&s_zonesMux);
    const bool hit = strcmp(s_zones.z[zone].sensorId, sensorId) == 0;
    if (hit) out = s_zones.z[zone];
    portEXIT_CRITICAL(&s_zonesMux);
    return hit;
}

// ---------------------------------------------------------------------------
static void copyField(char* dst, size_t cap, JsonVariantConst v) {
    dst[0] = '\0';
    const char* s = v.as<const char*>();
    if (!s) return;
    strncpy(dst, s, cap - 1);
    dst[cap - 1] = '\0';
}

static void readZone(KindleSlot& s, JsonObjectConst o) {
    s = KindleSlot{};
    copyField(s.sensorId, sizeof(s.sensorId), o["sensor"]);
    copyField(s.metric,   sizeof(s.metric),   o["metric"]);
    copyField(s.label,    sizeof(s.label),    o["label"]);
    s.decimals = (uint8_t)(o["decimals"] | (int)KSLOT_DECIMALS_AUTO);
    s.flags    = (uint8_t)(o["flags"]    | (int)KSLOTF_UNIT);
    s.ink      = (uint8_t)(o["ink"]      | (int)KINK_BLACK);
}

// The one earlier shape this file ever had: a "slots" ARRAY of readings that
// packed themselves into rows, from the build before the layout became nine
// named places. Nothing was released on it, but a device that ran it has the
// reader's sensor ids in that file, and those are the tedious part to type
// again — so the array is poured into the places in the order it was written
// rather than thrown away. Sizes are dropped: a place decides its own now.
static void adoptLegacyArray(KindleZones& out, JsonArrayConst arr) {
    static const uint8_t ORDER[] = { KZ_HERO, KZ_BIG, KZ_G1, KZ_G2, KZ_G3,
                                     KZ_G4, KZ_G5, KZ_G6,
                                     KZ_IN1, KZ_IN2, KZ_IN3 };
    int n = 0;
    for (JsonObjectConst o : arr) {
        if (n >= (int)(sizeof(ORDER) / sizeof(ORDER[0]))) break;
        KindleSlot s;
        readZone(s, o);
        if (!s.used()) continue;
        out.z[ORDER[n++]] = s;
    }
    Log.printf("[kindle] %d old slot(s) migrated\n", n);
}

bool kdSlotsLoad(fs::FS& fs, KindleZones& out,
                 const char* outdoorId, const char* indoorId,
                 const char* path, uint32_t waitMs) {
    s_pending = false;
    s_configured = false;
    // Whatever happens below, the caller ends up with a usable configuration.
    // Starting from the defaults rather than from empty means a parse failure
    // shows the dashboard somebody had before, not a blank page.
    kdZonesDefault(out, outdoorId, indoorId);

    // Locked for the same reason the save is, and it is not only a boot path:
    // registerKindleDashboard() runs after _initPlatform() has started
    // StorageTask, so the recovery rename and the quarantine below can land
    // while CSV rows are being appended. A null handle means the pipeline is
    // not up yet and there is nothing to serialise against.
    MutexGuard guard(fsMutex, pdMS_TO_TICKS(waitMs));
    if (fsMutex && !guard.isLocked()) {
        s_pending = true;
        Log.println("[kindle] fs busy: default layout");
        return false;
    }

    // Finish a rename interrupted by a power cut mid-save.
    String tmp = String(path) + ".new";
    if (fs.exists(tmp.c_str())) {
        if (!fs.exists(path)) fs.rename(tmp.c_str(), path);
        else                  fs.remove(tmp.c_str());
    }

    if (!fs.exists(path)) return true;   // never configured — defaults stand

    File f = fs.open(path, FILE_READ);
    if (!f) { s_pending = true; return false; }

    // rename() will not overwrite, so an earlier quarantine has to go first or
    // every subsequent bad file is left in place and re-read on the next boot.
    const String bad = String(path) + ".corrupt";

    const size_t sz = f.size();
    if (sz > KINDLE_SLOTS_MAX_BYTES) {
        Log.printf("[kindle] %s %u B > %u, quarantined\n",
                      path, (unsigned)sz, (unsigned)KINDLE_SLOTS_MAX_BYTES);
        f.close();
        fs.remove(bad.c_str());
        fs.rename(path, bad.c_str());
        return false;
    }

    JsonDocument doc;
    const DeserializationError err = deserializeJsonFile(doc, f);
    f.close();
    // Out of heap is not a bad file (the size was checked above): keep it.
    if (err == DeserializationError::NoMemory) {
        s_pending = true;
        Log.printf("[kindle] %s: no memory\n", path);
        return false;
    }
    if (err) {
        Log.printf("[kindle] %s: %s, quarantined\n", path, err.c_str());
        fs.remove(bad.c_str());
        fs.rename(path, bad.c_str());
        return false;
    }

    s_configured = true;
    JsonObjectConst zones = doc["zones"].as<JsonObjectConst>();
    if (zones.isNull()) {
        JsonArrayConst legacy = doc["slots"].as<JsonArrayConst>();
        if (!legacy.isNull()) {
            out.clear();
            adoptLegacyArray(out, legacy);
            kdZonesClamp(out);
            return true;
        }
        // Valid JSON with neither. Distinct from a corrupt file: it may be a
        // deliberate "show nothing", so it is honoured rather than replaced
        // with the defaults.
        out.clear();
        return true;
    }

    // EVERY PLACE IS RESET FIRST. Reading the file over the top of the defaults
    // would mean a place the reader deliberately emptied came back on the next
    // boot, because the file simply has no key for it.
    out.clear();
    copyField(out.groupOut, sizeof(out.groupOut), doc["groups"]["out"]);
    copyField(out.groupIn,  sizeof(out.groupIn),  doc["groups"]["in"]);

    int loaded = 0;
    for (JsonPairConst kv : zones) {
        const uint8_t z = kdZoneFromKey(kv.key().c_str());
        if (z >= KZ_COUNT) continue;             // a place a later build knows about
        JsonObjectConst o = kv.value().as<JsonObjectConst>();
        if (o.isNull()) continue;
        KindleSlot s;
        readZone(s, o);
        if (!s.used()) continue;                 // stored empty is empty
        out.z[z] = s;
        loaded++;
    }

    kdZonesClamp(out);
    Log.printf("[kindle] %d place(s) loaded from %s\n", loaded, path);
    return true;
}

// ---------------------------------------------------------------------------
bool kdSlotsSave(fs::FS& fs, const KindleZones& zones, const char* path) {
    // Clamped on a COPY before writing. Storing something a renderer would
    // refuse and then reading it back as though it had been checked is how a
    // bad value becomes permanent.
    KindleZones tidy = zones;
    kdZonesClamp(tidy);

    JsonDocument doc;
    if (tidy.groupOut[0]) doc["groups"]["out"] = jsonCopy(tidy.groupOut);
    if (tidy.groupIn[0])  doc["groups"]["in"]  = jsonCopy(tidy.groupIn);

    JsonObject zo = doc["zones"].to<JsonObject>();
    for (int i = 0; i < KZ_COUNT; i++) {
        const KindleSlot& s = tidy.z[i];
        if (!s.used()) continue;                  // an empty place writes no key
        JsonObject o = zo[kdZoneKey((uint8_t)i)].to<JsonObject>();
        o["sensor"] = jsonCopy(s.sensorId);
        o["metric"] = jsonCopy(s.metric);
        if (s.label[0]) o["label"] = jsonCopy(s.label);     // omit when it is the default
        o["flags"] = s.flags;
        if (s.decimals != KSLOT_DECIMALS_AUTO) o["decimals"] = s.decimals;
        if (s.ink != KINK_BLACK) o["ink"] = s.ink;   // omit when it is the default
    }

    // Out of heap, ArduinoJson leaves values out and says so only here: written
    // as it is, the file would parse perfectly and be short of places.
    if (doc.overflowed()) {
        Log.println("[kindle] out of memory: not saved");
        return false;
    }

    // Pillar 1.3, which this function did not observe at all: it runs on the
    // async web task (POST /api/kindle/slots) and writes the same volume
    // StorageTask appends CSV rows to. Two writers inside littlefs's metadata
    // is the corruption that does not reproduce on the bench.
    MutexGuard guard(fsMutex, pdMS_TO_TICKS(2000));
    if (fsMutex && !guard.isLocked()) {
        Log.println("[kindle] fs busy: not saved");
        return false;
    }

    // /config/ may not exist on a device that has never written a module file.
    if (!fs.exists("/config")) fs.mkdir("/config");

    const String tmp = String(path) + ".new";
    File f = fs.open(tmp.c_str(), FILE_WRITE);
    if (!f) {
        Log.printf("[kindle] open %s failed\n", tmp.c_str());
        return false;
    }
    const size_t want    = measureJson(doc);
    const size_t written = serializeJson(doc, static_cast<Print&>(f));
    f.close();
    // A SHORT WRITE IS NOT A SUCCESS. `written == 0` was the only rejection,
    // so a full volume that took half the document renamed that half into
    // place, and the next boot quarantined it as corrupt — losing the layout
    // to the one failure this temp-file dance exists to survive.
    if (written == 0 || written < want) {
        Log.printf("[kindle] wrote %u of %u B, old kept\n",
                      (unsigned)written, (unsigned)want);
        fs.remove(tmp.c_str());
        return false;
    }

    // RENAME FIRST, remove only if that fails. The comment here used to claim
    // "the old file stays intact until the new one is complete on disk, so a
    // power cut costs the change and not the layout" — above a remove() that
    // deleted the old file BEFORE the rename, which is the one sequence where
    // a power cut loses both. LittleFS rename overwrites the destination
    // atomically, so the remove was never needed there; FAT rename refuses an
    // existing target, which is the case the fallback is for. Same shape as
    // ModuleRegistry::saveAll and atomicWrite().
    if (fs.rename(tmp.c_str(), path) ||
        (fs.exists(path) && fs.remove(path) && fs.rename(tmp.c_str(), path))) {
        s_configured = true;
        return true;
    }

    Log.printf("[kindle] rename %s failed\n", tmp.c_str());
    fs.remove(tmp.c_str());
    return false;
}

// ---------------------------------------------------------------------------
void kdSlotsBegin(fs::FS& fs, const char* outdoorId, const char* indoorId, uint32_t waitMs) {
    // Aside, and then in one piece: the load starts from the built-in places,
    // and ProcessingTask is reading these.
    std::unique_ptr<KindleZones> fresh(new (std::nothrow) KindleZones);
    if (!fresh) { s_pending = true; return; }
    kdSlotsLoad(fs, *fresh, outdoorId, indoorId, KINDLE_SLOTS_FILE, waitMs);
    kdSlotsSet(*fresh);
}

bool kdSlotsPending()    { return s_pending; }
bool kdSlotsConfigured() { return s_configured; }

#endif  // FEATURE_KINDLE_DASHBOARD
