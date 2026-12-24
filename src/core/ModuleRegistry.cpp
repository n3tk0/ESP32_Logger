#include "ModuleRegistry.h"
#include "LogRing.h"   // Log: Serial + the RTC log ring (/api/log)
#include "../pipeline/DataPipeline.h"
#include "../utils/MutexGuard.h"
#include <LittleFS.h>
#include "../utils/JsonIO.h"

ModuleRegistry moduleRegistry;

// Move an unusable file aside so the next boot writes a fresh one instead of
// failing on the same bytes forever.  Derived from `path` and not spelled out:
// loadAll/saveAll take the path as a parameter (a host test and a future second
// registry both pass their own), and a hardcoded name renamed somebody else's
// file while leaving the broken one in place.
static void quarantine(fs::FS& fs, const char* path) {
    if (!path) return;
    String bad = String(path) + ".corrupt";
    if (fs.exists(bad.c_str())) fs.remove(bad.c_str());  // FAT rename won't overwrite
    if (!fs.rename(path, bad.c_str())) {
        Log.printf("[ModuleRegistry] could not move %s aside — removing\n", path);
        fs.remove(path);
    }
}

// ---------------------------------------------------------------------------
bool ModuleRegistry::add(IModule* mod) {
    if (!mod) return false;
    if (_count >= MAX_MODULES) {
        Log.println(F("[ModuleRegistry] MAX_MODULES reached"));
        return false;
    }
    if (getById(mod->getId()) != nullptr) {
        Log.printf("[ModuleRegistry] duplicate id: %s\n", mod->getId());
        return false;
    }
    _modules[_count++] = mod;
    return true;
}

// ---------------------------------------------------------------------------
IModule* ModuleRegistry::getById(const char* id) const {
    if (!id) return nullptr;
    for (int i = 0; i < _count; i++) {
        if (strcmp(_modules[i]->getId(), id) == 0) return _modules[i];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
bool ModuleRegistry::loadAll(fs::FS& fs, const char* path) {
    if (_count == 0) return true;  // phase-1 no-op when nothing registered

    // Crash-recovery: if a previous saveAll() died between close and rename,
    // a .new sibling is still around.  Complete the rename if the canonical
    // file is missing, otherwise drop the stale tempfile.
    String tmp = String(path) + ".new";
    if (fs.exists(tmp.c_str())) {
        if (!fs.exists(path)) {
            fs.rename(tmp.c_str(), path);
        } else {
            fs.remove(tmp.c_str());
        }
    }

    File f = fs.open(path, FILE_READ);
    if (!f) {
        Log.printf("[ModuleRegistry] %s not found, using defaults\n", path);
        return true;  // absence is fine — modules keep compile-time defaults
    }

    // Cap the parse input so a corrupted or oversize file can't OOM the device.
    // Realistic worst case is a few KB (see MAX_FILE_BYTES rationale in .h).
    size_t sz = f.size();
    if (sz > MAX_FILE_BYTES) {
        Log.printf("[ModuleRegistry] %s too large (%u B, cap %u) — quarantining\n",
                      path, (unsigned)sz, (unsigned)MAX_FILE_BYTES);
        f.close();
        quarantine(fs, path);
        saveAll(fs, path);
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJsonFile(doc, f);
    f.close();
    // Out of heap is not a bad file: the size was checked above, so NoMemory
    // here means the read buffer or the document did not fit right now.
    // Keep the file and run on defaults until the next boot.
    if (err == DeserializationError::NoMemory) {
        Log.printf("[ModuleRegistry] %s: out of memory — file kept\n", path);
        return false;
    }
    if (err) {
        Log.printf("[ModuleRegistry] parse error: %s — quarantining\n", err.c_str());
        quarantine(fs, path);
        saveAll(fs, path);
        return false;
    }

    JsonObjectConst modules = doc["modules"].as<JsonObjectConst>();
    if (modules.isNull()) return true;  // empty-but-valid file

    int failed = 0;
    for (int i = 0; i < _count; i++) {
        JsonObjectConst slice = modules[_modules[i]->getId()].as<JsonObjectConst>();
        if (slice.isNull()) continue;
        bool en = slice["enabled"] | true;
        _modules[i]->setEnabled(en);
        if (!_modules[i]->load(slice)) {
            Log.printf("[ModuleRegistry] load FAILED for %s\n", _modules[i]->getId());
            failed++;
        }
    }
    if (failed > 0) {
        Log.printf("[ModuleRegistry] %d module(s) failed to load — defaults retained\n", failed);
    }
    return (failed == 0);
}

// ---------------------------------------------------------------------------
bool ModuleRegistry::saveAll(fs::FS& fs, const char* path) const {
    if (_count == 0) return true;  // phase-1 no-op

    MutexGuard guard(fsMutex, pdMS_TO_TICKS(2000));
    if (fsMutex && !guard.isLocked()) {
        Log.println("[ModuleRegistry] saveAll: fsMutex timeout");
        return false;
    }

    // Ensure /config exists (LittleFS auto-creates intermediate dirs on some
    // cores but not reliably — mkdir is cheap if already present).
    fs.mkdir("/config");

    JsonDocument doc;
    doc["version"] = 1;
    JsonObject modules = doc["modules"].to<JsonObject>();
    bool allOk = true;
    for (int i = 0; i < _count; i++) {
        JsonObject slice = modules[_modules[i]->getId()].to<JsonObject>();
        slice["enabled"] = _modules[i]->isEnabled();
        if (!_modules[i]->save(slice)) {
            Log.printf("[ModuleRegistry] save() failed for %s\n", _modules[i]->getId());
            allOk = false;
        }
    }
    if (!allOk) return false;
    // Out of memory while building it: ArduinoJson leaves values out without
    // failing, and the file would come back with those settings at defaults.
    if (doc.overflowed()) {
        Log.println("[ModuleRegistry] not enough memory: not saved");
        return false;
    }

    // Crash-safe write: serialize to a sibling .new file, fsync via close,
    // then rename over the real target.  A power loss during write leaves
    // the old file intact; a crash between close and rename leaves a stray
    // .new which the next boot can garbage-collect on demand.
    String tmp = String(path) + ".new";
    File f = fs.open(tmp.c_str(), FILE_WRITE);
    if (!f) {
        Log.printf("[ModuleRegistry] cannot open %s for write\n", tmp.c_str());
        return false;
    }
    size_t want    = measureJson(doc);
    size_t written = serializeJson(doc, static_cast<Print&>(f));
    f.close();
    if (written == 0 || written < want) {
        Log.printf("[ModuleRegistry] save TRUNCATED: %u of %u bytes — discarding\n",
                      (unsigned)written, (unsigned)want);
        fs.remove(tmp.c_str());
        return false;
    }
    // LittleFS rename() overwrites the destination atomically when it
    // exists, so we deliberately DON'T remove() first — doing so would
    // create a window where neither file is present if power drops
    // between remove and rename.  On SD/FAT, rename-over-existing fails,
    // so we probe the FS type and remove first only on non-LittleFS.
    if (&fs != static_cast<fs::FS*>(&LittleFS) && fs.exists(path)) {
        fs.remove(path);
    }
    if (!fs.rename(tmp.c_str(), path)) {
        Log.printf("[ModuleRegistry] rename %s -> %s failed\n", tmp.c_str(), path);
        fs.remove(tmp.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
void ModuleRegistry::startAll() {
    for (int i = 0; i < _count; i++) {
        if (!_modules[i]->isEnabled()) continue;
        if (!_modules[i]->start()) {
            Log.printf("[ModuleRegistry] %s start() requested restart\n",
                          _modules[i]->getId());
        }
    }
}

// ---------------------------------------------------------------------------
void ModuleRegistry::toIndexJson(JsonArray arr) const {
    for (int i = 0; i < _count; i++) {
        JsonObject o = arr.add<JsonObject>();
        o["id"]      = _modules[i]->getId();
        o["name"]    = _modules[i]->getName();
        o["enabled"] = _modules[i]->isEnabled();
        o["hasUI"]   = _modules[i]->hasUI();
        const char* desc = _modules[i]->getDescription();
        if (desc && desc[0]) o["description"] = desc;
        JsonObject st = o["status"].to<JsonObject>();
        _modules[i]->statusJson(st);
        if (st.size() == 0) o.remove("status");   // no live signal → UI fallback
    }
}

// ---------------------------------------------------------------------------
bool ModuleRegistry::toDetailJson(const char* id, JsonObject out) const {
    IModule* m = getById(id);
    if (!m) return false;
    out["id"]      = m->getId();
    out["name"]    = m->getName();
    out["enabled"] = m->isEnabled();
    out["hasUI"]   = m->hasUI();
    const char* desc = m->getDescription();
    if (desc && desc[0]) out["description"] = desc;
    JsonObject st = out["status"].to<JsonObject>();
    m->statusJson(st);
    if (st.size() == 0) out.remove("status");
    JsonObject cfg = out["config"].to<JsonObject>();
    (void)m->save(cfg);
    // The form's schema is not in here: it is served gzipped, as stored, from
    // GET /api/modules/:id/schema.
    return true;
}
