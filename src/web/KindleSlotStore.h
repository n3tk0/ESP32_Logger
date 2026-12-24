// ============================================================================
// src/web/KindleSlotStore.h — loading and saving what goes in the eleven places
//
// A FILE, NOT config.bin, and the split is the one this codebase already makes
// everywhere else: scalar settings — the face, the formats, the refresh
// cadence — live in the binary struct, and configured *things* live in JSON
// under /config/. Eleven places of three short strings each is a configured
// thing.
//
// The practical difference is that it costs no migration. Every field added to
// DeviceConfig changes sizeof() and puts every deployed device through
// loadConfig()'s migration path, which is exactly the machinery that reset
// everybody's configuration when KindleConfig grew by 33 bytes and the version
// was not bumped. Eleven places would have been another 600 bytes of it.
//
// Crash-safety and quarantine follow ModuleRegistry: write to .new and rename,
// finish an interrupted rename on the next boot, and move a file that will not
// parse aside rather than dying on it every time the page is opened.
// ============================================================================
#pragma once

#include "../setup.h"

#ifdef FEATURE_KINDLE_DASHBOARD

#include <FS.h>
#include "KindleSlots.h"

#ifndef KINDLE_SLOTS_FILE
#  define KINDLE_SLOTS_FILE "/config/kindle_slots.json"
#endif

/// Cap on the file we will parse. Eleven places of three short strings comes to
/// well under a kilobyte; four is room for formatting and future fields, and
/// it stops a corrupted length making the parser ask for the heap.
#ifndef KINDLE_SLOTS_MAX_BYTES
#  define KINDLE_SLOTS_MAX_BYTES 4096
#endif

/// Read the configuration.
///
/// An absent file is not an error: it means "never configured", and the caller
/// gets the defaults, which reproduce the dashboard as it was before any of
/// this was configurable. A file that will not parse IS an error, and is
/// renamed aside so the next boot starts clean instead of failing the same way
/// forever.
///
/// `outdoorId`/`indoorId` seed the defaults; they are the existing
/// config.kindle sensor ids.
bool kdSlotsLoad(fs::FS& fs, KindleZones& out,
                 const char* outdoorId, const char* indoorId,
                 const char* path = KINDLE_SLOTS_FILE, uint32_t waitMs = 2000);

/// Write it. Clamps before writing, so a bad configuration cannot be stored and
/// read back as if it had been checked.
bool kdSlotsSave(fs::FS& fs, const KindleZones& zones,
                 const char* path = KINDLE_SLOTS_FILE);

/// What the dashboard is currently drawing. Loaded once at boot and replaced by
/// a successful POST, on the web server's task, which is also the one every
/// renderer runs on: they read it with no lock. Any other task asks
/// kdSlotFor().
const KindleZones& kdSlots();

/// Replace it, whole, against kdSlotFor().
void kdSlotsSet(const KindleZones& zones);

/// Place `zone`, when it shows something of this sensor: a copy, from any task.
bool kdSlotFor(int zone, const char* sensorId, KindleSlot& out);

/// Load into kdSlots() at boot.
void kdSlotsBegin(fs::FS& fs, const char* outdoorId, const char* indoorId,
                  uint32_t waitMs = 2000);

/// The file is there and was not read — the card was busy, or there was no
/// memory for it. kdSlots() then holds the defaults, and saving those would
/// replace a layout nobody has seen: the editor is refused until a retry reads
/// it (kindleSlotsReady()). A file that was read and found bad is not this.
bool kdSlotsPending();

/// Somebody has set the places up: they came from the file, or were saved.
bool kdSlotsConfigured();

#endif  // FEATURE_KINDLE_DASHBOARD
