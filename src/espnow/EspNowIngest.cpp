#include "EspNowIngest.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)

#ifdef FEATURE_ESPNOW_INGEST

#include <esp_idf_version.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <string.h>
#include <time.h>
#include <Preferences.h>

#include "EspNowAuth.h"
#include "../nodes/NodeCfgStore.h"  // remote configuration, docs/NODE_CONFIG.md §5
#include "../nodes/NodeFwStore.h"   // firmware updates, docs/NODE_OTA.md §4
#include "../core/EventLog.h"   // the clock-skew warning outlives the serial cable
#include "../core/Globals.h"    // bootCount, to tie a log line to a boot
#include "../pipeline/DataPipeline.h"   // fsMutex
#include "../sensors/RemoteIngest.h"
#include "../utils/AtomicWrite.h"
#include "../utils/MutexGuard.h"

/// Encrypted peers the driver holds: IDF 4.4's default (6) on the C3 and S3,
/// and what the prebuilt Arduino libraries were compiled with.
#ifdef ESP_NOW_MAX_ENCRYPT_PEER_NUM
static constexpr int ESPNOW_ENCRYPT_PEERS = ESP_NOW_MAX_ENCRYPT_PEER_NUM;
#else
static constexpr int ESPNOW_ENCRYPT_PEERS = 6;
#endif

// ============================================================================
// WHICH TASK DOES WHAT, AND WHY IT MATTERS
// ============================================================================
// Two tasks touch the state in this file:
//
//   the WiFi task    runs onRecv(). Validates the frame, sends the ACK, and
//                    parks the rest. Nothing else.
//   an ordinary task runs espnowIngestTick() from loop(). Does all the
//                    thinking: sequence numbers, battery history, the
//                    handshake, the filesystem, and the handoff to
//                    RemoteIngest.
//
// The split is not stylistic. ESP-IDF's own documentation says the receive
// callback runs on the WiFi task and that lengthy work there is a mistake,
// and "lengthy" covers an HMAC, a flash write, and a walk of a 32-entry
// mailbox — all of which the naive version of this file did inside the
// callback.
//
// THE ONE EXCEPTION is the ACK, which IS sent from the callback. The node is
// holding its radio in receive waiting for it and every millisecond of that
// wait is battery it does not get back. Handing the reply to another task
// first would be tidier and would cost the node exactly the thing the reply
// exists to be. esp_now_send() queues to the driver and does not block, so it
// stays short.
//
// If that turns out to misbehave from inside the callback on real hardware,
// the fix is a small high-priority task fed by this same ring: the node
// tolerates tens of milliseconds, so a task hop is affordable. It is written
// this way first because it is simpler. This is the choice in this file most
// likely to need revisiting on a board.
//
// LOCKING
// -------
// One spinlock for the node table, one for the ring. Neither is ever held
// while the other is taken, and — the rule that matters — the node lock is
// never held across a RemoteIngest::put(), which takes a spinlock of its own.
// The tick does its integer bookkeeping under the lock, copies out what it
// needs, releases, and only then hands readings on.
// ============================================================================

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------
// One shared key for every node, set at build time and flashed into both
// sides:
//
//   -DFEATURE_ESPNOW_INGEST -DESPNOW_LMK='"16-byte-secret!!"'
//
// A per-node key would be better — one compromised node would then not be
// every node — but it needs somewhere to store eight of them and a UI to
// enter them, and this feature has neither yet. For one to three nodes on a
// home network the shared key is the right trade, and it is written down here
// rather than left for someone to discover.
//
// The PMK encrypts the LMK on the air during peer setup. It is not a secret
// in the same sense — both ends must simply agree — but it must be 16 bytes.
#ifndef ESPNOW_LMK
#  define ESPNOW_LMK "change-this-key!"
#endif
#ifndef ESPNOW_PMK
#  define ESPNOW_PMK "esp32-logger-pmk"
#endif

// sizeof includes the terminator, so 17 is a 16-character key. A shorter one
// would read past the literal when copied into esp_now_peer_info_t::lmk.
static_assert(sizeof(ESPNOW_LMK) == 17, "ESPNOW_LMK must be exactly 16 characters");
static_assert(sizeof(ESPNOW_PMK) == 17, "ESPNOW_PMK must be exactly 16 characters");

// ESPNOW_BOOT_PAIRING_S now lives in EspNowIngest.h: the web interface's
// pairing button defaults to the same duration, and two copies of a number
// two files apart is one copy too many.

static const char* NODES_FILE = "/espnow_nodes.bin";

/// Bumped when EspNowNode's layout changes, so a stale file is discarded
/// rather than read as garbage. The file holds raw structs — it is internal,
/// small, and rewritten whole — so there is nothing to migrate.
static const uint32_t NODES_MAGIC = 0x454E3031;  // "EN01"

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static EspNowNodeTable   s_nodes;
static portMUX_TYPE      s_nodeMux = portMUX_INITIALIZER_UNLOCKED;

static EspNowIngestStats s_stats;
static bool              s_up          = false;
static uint32_t          s_pairUntilMs = 0;
static bool              s_dirty       = false;   ///< table changed, needs saving
static uint32_t          s_lastDay     = 0;       ///< last day written to flash
static uint8_t           s_offlineIntervals = 0;  // 0 = use ESPNOW_OFFLINE_INTERVALS

/// Frames the callback parked for the tick to deal with.
///
/// Four slots: several nodes reporting on the same second is the only way to
/// fill it, and the tick runs every loop() iteration. Overflow is counted
/// rather than silently dropped, because "the ring filled" and "nothing ever
/// arrived" are very different problems with the same symptom.
///
/// The frame is kept as it arrived rather than decoded: DATA, DATA2 and
/// CFG_ACK all come through here, and DATA2 is variable length. The tick
/// decodes; the callback only proves (espnowValidate) that it can.
struct RxFrame {
    uint8_t mac[6];   ///< kept for the log line when a frame names no known node
    uint8_t type;     ///< EN_MSG_DATA, EN_MSG_DATA2, EN_MSG_CFG_ACK or EN_MSG_FW_DONE
    uint8_t len;
    uint8_t buf[ESPNOW_MAX_FRAME];
};
static const int    RX_RING = 4;
static RxFrame      s_ring[RX_RING];
static int          s_ringHead = 0;    ///< advanced by the tick
static int          s_ringTail = 0;    ///< advanced by the callback
static portMUX_TYPE s_ringMux  = portMUX_INITIALIZER_UNLOCKED;

/// One pending DISCOVER, waiting for the tick to verify its signature.
///
/// One slot and not a queue: pairing is a human-initiated, one-node-at-a-time
/// act, and a node that is ignored because another was mid-handshake simply
/// sweeps and tries again. A queue here would be machinery for a case that
/// does not happen.
static DiscoverMsg s_pendingDiscover;
static uint8_t     s_pendingMac[6];
static volatile bool s_pendingValid = false;

// ---------------------------------------------------------------------------
// Remote configuration — what the receive callback needs, mirrored
// ---------------------------------------------------------------------------
// The config store (src/nodes/NodeCfgStore) lives behind a mutex and a
// filesystem, and the receive callback may take neither. So the tick copies
// in, per table slot and under s_nodeMux, exactly what the callback answers
// from:
//
//   s_cfgHave/Rev  whether a config is held and its desired rev — enough to
//                  work out the rev a CFG_REPORT is adopted at (ncr::planReport)
//                  and answer it at once, while the node is still listening;
//   s_cfgDoc       the desired config, already rendered as the radio carries
//                  it, for a node that is due one — so a CFG_GET is a memcpy of
//                  one slice and a send, not a file read and a JSON encode.
//                  Heap, and only while that node is pending: a few hundred
//                  bytes each, freed once it has applied;
//   s_cfgPend      the ACK flag (EN_ACK_CFG_PENDING): set only once the doc is
//                  ready, so a node is never told to ask for something that
//                  is not there to be sent.
//
// Refreshed whenever the store's generation moves (or the table changes).
// Parallel arrays and not EspNowNode fields for the reason the skew array
// gives: the table is persisted as raw structs.
static bool      s_cfgHave[EspNowNodeTable::CAP]   = {false};
static bool      s_cfgPend[EspNowNodeTable::CAP]   = {false};
static uint16_t  s_cfgRev[EspNowNodeTable::CAP]    = {0};
static char*     s_cfgDoc[EspNowNodeTable::CAP]    = {nullptr};
static uint16_t  s_cfgDocLen[EspNowNodeTable::CAP] = {0};
static uint16_t  s_cfgDocRev[EspNowNodeTable::CAP] = {0};
static uint32_t  s_cfgMirrorGen = 0;   ///< store generation mirrored; 0 = resync

/// One CFG_REPORT being reassembled, and one completed one waiting for the
/// tick to adopt. One and not one per node (a whole report is 1 KB): a node
/// reports on its first wake after boot and after a local edit, rarely two at
/// once — except after a power cut, when every node boots together. So a
/// transfer in progress is HELD: another node's first slice is dropped while
/// the current one's last slice is under EN_CFG_HOLD_MS old (espnowCfgHeld()),
/// rather than wiping it, and a stalled one is given up after that. Every
/// complete report is answered (CFG, total 0), the one after a boot as well
/// as a local one, and a node keeps reporting — on later wakes, under its
/// report backoff — until it hears that answer. So a node that lost the slot
/// (its slices dropped, or the tick had not yet taken the last report) has
/// its report land on a later wake instead of at its next boot.
static EnCfgAssembler  s_asm;
static uint32_t        s_asmMs = 0;             ///< millis() of s_asm's last accepted slice
static ncr::ReportPlan s_reportPlan;            ///< what the callback decided (and said)
static volatile bool   s_reportReady = false;   ///< s_asm holds a complete report

/// The last local report adopted per slot — a hash of its bytes and rev — and
/// the rev it was adopted at. A node that missed the answer repeats the same
/// report on a later wake (§5) and must be told the same rev, not adopted
/// again at a new one.
static uint32_t s_repHash[EspNowNodeTable::CAP] = {0};
static uint16_t s_repRev[EspNowNodeTable::CAP]  = {0};

// ---------------------------------------------------------------------------
// Firmware updates — docs/NODE_OTA.md §4
// ---------------------------------------------------------------------------
// Same arrangement as the config: the store (src/nodes/NodeFwStore) is behind
// a mutex and an SD card, so the tick mirrors what the callback answers from.
//
//   s_fwSt     per slot, under s_nodeMux: the node's target status — the ACK
//              flag (nfr::ackFlag) and whether a FW_GET is served at all;
//   s_fwImg    under s_fwMux: the image's id, size, minMv, attempt, serial;
//   s_fwServe  under s_fwMux: the two 4 KB windows of it (nfr::Serve), which
//              the callback answers from and the tick fills from SD.
//
// One transfer at a time (s_fwOwner): a C3 image is ~1 MB and 8 KB of windows
// is what the collector can spare, not 8 KB per node. The buffer exists only
// while a transfer is live and is freed by the tick after nfr::IDLE_MS of
// silence. Only the tick allocates, fills and frees it; the callback only
// reads a window the tick has published.
//
// Its own spinlock, not s_nodeMux: the callback takes s_nodeMux for the slot
// and releases it before s_fwMux, so the two are never held together.
static uint8_t      s_fwSt[EspNowNodeTable::CAP] = {0};
static uint32_t     s_fwMirrorGen = 0;   ///< store generation mirrored; 0 = resync
static portMUX_TYPE s_fwMux       = portMUX_INITIALIZER_UNLOCKED;
static NodeFwImage  s_fwImg       = {};  ///< size 0 = no image
static nfr::Serve   s_fwServe     = { {{0, 0}, {0, 0}}, -1, 0, false, 0, 0 };
static uint8_t*     s_fwBuf       = nullptr;   ///< 2 × nfr::WIN, while a transfer is live
static uint8_t      s_fwOwner     = 0;         ///< node id of the transfer, 0 = none
static uint32_t     s_fwLastMs    = 0;         ///< millis() of its last FW_GET
static uint32_t     s_fwProgOff   = 0;         ///< its last requested offset...
static bool         s_fwProg      = false;     ///< ...not yet handed to the store

// ---------------------------------------------------------------------------
// How far each node's clock is from ours
// ---------------------------------------------------------------------------
// Measured HERE and not reported by the node, because the node is the one with
// a battery. Every DATA frame already carries the node's own epoch, and this
// collector has a real clock, so the difference is free: no extra byte on the
// air, no extra wake, and — the part that matters on a device that deep sleeps
// — not one flash write on the node to record something only readable with a
// cable attached.
//
// Kept beside the table rather than inside EspNowNode. Adding a field there
// changes sizeof(), which makes loadNodes() discard the saved file and costs
// every deployed node a re-pair. A live measurement retaken on the next report
// has no business surviving a reboot at that price.
//
// Positive means the node is BEHIND us, which is the direction an RC-timed
// deep sleep drifts.
static int32_t s_skew[EspNowNodeTable::CAP]      = {0};
static bool    s_haveSkew[EspNowNodeTable::CAP]  = {false};
/// millis() of the last log line per node, so a badly drifting node writes
/// one line an hour and not one a minute.
static uint32_t s_skewLoggedMs[EspNowNodeTable::CAP] = {0};

#ifndef ESPNOW_SKEW_WARN_S
#  define ESPNOW_SKEW_WARN_S 60
#endif
#ifndef ESPNOW_SKEW_LOG_INTERVAL_MS
#  define ESPNOW_SKEW_LOG_INTERVAL_MS 3600000UL
#endif

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static inline uint32_t nowEpoch() {
    const uint32_t t = (uint32_t)time(nullptr);
    // Below this the clock has never been set, and telling a node it is 1970
    // is worse than telling it nothing: it would timestamp a buffered burst
    // with a date that is then thrown away at the far end.
    return (t >= 1000000000u) ? t : 0;
}

static inline uint8_t currentChannel() {
    uint8_t ch = 0;
    wifi_second_chan_t sec;
    if (esp_wifi_get_channel(&ch, &sec) != ESP_OK) return 0;
    return ch;
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
// The node table has to survive a reboot or provisioning is lost every time
// the power blinks — and with it the battery history, which takes five days
// to rebuild before batteryDaysLeft() will answer again.
//
// Written whole, never in place: eight structs is well under a flash page,
// and a full rewrite cannot leave a half-updated record behind.
//
// Called only from the tick, so the node lock is taken here rather than by
// the caller. Nothing else in this file writes the filesystem.

// Persisting the node table, with a retry that is not a spin.
//
// s_dirty stays set when the write fails, which is right — the table still
// needs saving — but the tick runs from loop(), so "still needs saving" meant
// retrying the open thousands of times a second and printing a line each time.
// A full or broken filesystem does not heal inside a millisecond, and the log
// it produced would bury whatever else was wrong.
//
// So a failure buys a minute of quiet. The flag is untouched, so the retry
// still happens; it just happens at a rate that matches how fast a filesystem
// fault can plausibly clear.
static uint32_t s_saveRetryAtMs = 0;   ///< millis() before which not to retry

static bool saveNodes() {
    // Signed difference, so this stays correct across the millis() wrap.
    if (s_saveRetryAtMs != 0 && (int32_t)(s_saveRetryAtMs - millis()) > 0) return false;

    EspNowNode snap[EspNowNodeTable::CAP];
    taskENTER_CRITICAL(&s_nodeMux);
    for (int i = 0; i < EspNowNodeTable::CAP; i++) snap[i] = s_nodes.at(i);
    taskEXIT_CRITICAL(&s_nodeMux);

    // Pillar 1.3: every LittleFS write call site takes fsMutex. The tick runs
    // from loop() and StorageTask appends to the day's CSV on its own task —
    // LittleFS is not re-entrant across tasks, and two writers in its metadata
    // at once corrupt the directory or panic the core without either failure
    // naming the code that caused it. Taken after the snapshot above, so the
    // node spinlock and this mutex are never held at the same time.
    MutexGuard guard(fsMutex, pdMS_TO_TICKS(2000));
    if (fsMutex && !guard.isLocked()) {
        Log.println("[ESPNOW] fsMutex timeout — retrying in 60 s");
        s_saveRetryAtMs = millis() + 60000u;
        if (s_saveRetryAtMs == 0) s_saveRetryAtMs = 1;
        return false;
    }

    // Written beside the old file and renamed over it once every byte is in:
    // a full filesystem used to leave a short file, which the next boot
    // discarded — and every node had to be paired again.
    const bool ok = atomicWrite(LittleFS, NODES_FILE, [&snap](File& f) {
        return f.write((const uint8_t*)&NODES_MAGIC, sizeof(NODES_MAGIC)) == sizeof(NODES_MAGIC) &&
               f.write((const uint8_t*)snap, sizeof(snap)) == sizeof(snap);
    });
    if (!ok) {
        Log.println("[ESPNOW] could not write the node file "
                       "— retrying in 60 s");
        s_saveRetryAtMs = millis() + 60000u;
        if (s_saveRetryAtMs == 0) s_saveRetryAtMs = 1;   // 0 means "no backoff"
        return false;
    }
    s_dirty = false;
    s_saveRetryAtMs = 0;
    return true;
}

/// False when the filesystem was busy: nothing was read, and going on with an
/// empty table would let the next save write it over the good file.
static bool loadNodes() {
    // Same lock as saveNodes(), and needed for the same reason: this runs from
    // espnowIngestBegin(), which loop() calls once the network is up — after
    // TaskManager::init(), so StorageTask is already writing. The discards
    // below are removes, which is a write however it is spelled.
    MutexGuard guard(fsMutex, pdMS_TO_TICKS(2000));
    if (fsMutex && !guard.isLocked()) {
        Log.println("[ESPNOW] fsMutex timeout — reading the node table again shortly");
        return false;
    }

    if (!LittleFS.exists(NODES_FILE)) return true;

    File f = LittleFS.open(NODES_FILE, "r");
    if (!f) return false;

    const size_t want = sizeof(NODES_MAGIC) +
                        sizeof(EspNowNode) * (size_t)EspNowNodeTable::CAP;
    if (f.size() != want) {
        // A layout change, not corruption. Discard rather than reinterpret:
        // reading one struct as another produces nodes with plausible ids and
        // nonsense battery histories, which is worse than starting over.
        Log.printf("[ESPNOW] node file is %u bytes, expected %u — discarding\n",
                      (unsigned)f.size(), (unsigned)want);
        f.close();
        LittleFS.remove(NODES_FILE);
        return true;
    }

    uint32_t magic = 0;
    f.read((uint8_t*)&magic, sizeof(magic));
    if (magic != NODES_MAGIC) {
        Log.println("[ESPNOW] node file magic mismatch — discarding");
        f.close();
        LittleFS.remove(NODES_FILE);
        return true;
    }

    for (int i = 0; i < EspNowNodeTable::CAP; i++) {
        EspNowNode n{};
        f.read((uint8_t*)&n, sizeof(n));
        if (!n.used) continue;
        // lastSeenMs came from a previous boot's millis() and means nothing
        // now. Clearing everSeen is what makes a restored node read as
        // offline until it actually reports, rather than as freshly heard.
        n.lastSeenMs = 0;
        n.everSeen   = false;
        n.haveSeq    = false;
        taskENTER_CRITICAL(&s_nodeMux);
        s_nodes.at(i) = n;
        taskEXIT_CRITICAL(&s_nodeMux);
    }
    f.close();
    Log.printf("[ESPNOW] restored %d node(s)\n", s_nodes.count());
    return true;
}

// ---------------------------------------------------------------------------
// Peers
// ---------------------------------------------------------------------------

static bool addPeer(const uint8_t mac[6]) {
    if (esp_now_is_peer_exist(mac)) return true;

    esp_now_peer_info_t p{};
    memcpy(p.peer_addr, mac, 6);
    memcpy(p.lmk, ESPNOW_LMK, 16);
    // Channel 0 means "whatever the interface is on". The collector follows
    // its access point, so pinning a number here would break every peer the
    // first time the router moved.
    p.channel = 0;
    p.ifidx   = WIFI_IF_STA;
    p.encrypt = true;

    const esp_err_t rc = esp_now_add_peer(&p);
    if (rc != ESP_OK) {
        Log.printf("[ESPNOW] add_peer failed: %d\n", (int)rc);
        return false;
    }
    return true;
}

/// The broadcast pseudo-peer. ESP-NOW will not send to an address it has not
/// been told about, and that includes ff:ff:ff:ff:ff:ff. Unencrypted of
/// necessity: a broadcast has no peer to hold a key.
static bool addBroadcastPeer() {
    static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (esp_now_is_peer_exist(BCAST)) return true;

    esp_now_peer_info_t p{};
    memcpy(p.peer_addr, BCAST, 6);
    p.channel = 0;
    p.ifidx   = WIFI_IF_STA;
    p.encrypt = false;
    return esp_now_add_peer(&p) == ESP_OK;
}

// ---------------------------------------------------------------------------
// The receive callback — WiFi task
// ---------------------------------------------------------------------------

/// The table slot of `nodeId` if `mac` is the MAC it was paired with, else
/// -1. Config frames are encrypted with the shared key, so the radio already
/// proved the sender holds it; this stops one node speaking for another.
/// Caller holds s_nodeMux.
static int slotFor(const uint8_t* mac, uint8_t nodeId) {
    const int idx = s_nodes.indexOf(nodeId);
    if (idx < 0 || memcmp(s_nodes.at(idx).mac, mac, 6) != 0) return -1;
    return idx;
}

/// Answer a DATA frame.
///
/// A frame from a node we do not know still gets an answer, and it carries
/// EN_ACK_REDISCOVER: that is what sends a node whose collector was reflashed
/// back through pairing, instead of leaving it transmitting for months into
/// something that will never decode it.
static void sendAck(const uint8_t* mac, uint8_t nodeId, uint16_t seq) {
    bool     known    = false;
    bool     cfg      = false;
    bool     fw       = false;
    uint16_t interval = 0;

    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = slotFor(mac, nodeId);   // another board's number: pair again
    if (idx >= 0) {
        known    = true;
        // §5: with a config held the interval travels in it; any other value
        // here would undo an applied config on the node's next wake.
        interval = s_cfgHave[idx] ? 0 : s_nodes.at(idx).intervalS;
        cfg      = s_cfgPend[idx];
        fw       = nfr::ackFlag(s_fwSt[idx]);
    }
    taskEXIT_CRITICAL(&s_nodeMux);

    AckMsg a{};
    a.magic     = ESPNOW_MAGIC;
    a.ver       = ESPNOW_PROTO_VER;
    a.type      = EN_MSG_ACK;
    a.nodeId    = nodeId;
    a.ackSeq    = seq;
    // CFG_PENDING while desired.rev > applied_rev (§5). A node built before the
    // flag ignores the bit.
    a.flags     = known ? (uint8_t)((cfg ? EN_ACK_CFG_PENDING : 0) | (fw ? EN_ACK_FW_PENDING : 0))
                        : (uint8_t)EN_ACK_REDISCOVER;
    a.epoch     = nowEpoch();
    a.intervalS = interval;
    a.channel   = currentChannel();

    if (esp_now_send(mac, (const uint8_t*)&a, sizeof(a)) == ESP_OK) s_stats.acksSent++;
}

/// Park a frame for the tick. False when the ring is full.
static bool ringPush(const uint8_t* mac, uint8_t type, const void* data, int len) {
    taskENTER_CRITICAL(&s_ringMux);
    const int next = (s_ringTail + 1) % RX_RING;
    const bool room = next != s_ringHead;
    if (room) {
        memcpy(s_ring[s_ringTail].mac, mac, 6);
        s_ring[s_ringTail].type = type;
        s_ring[s_ringTail].len  = (uint8_t)len;
        memcpy(s_ring[s_ringTail].buf, data, (size_t)len);
        s_ringTail = next;
    }
    taskEXIT_CRITICAL(&s_ringMux);
    if (!room) s_stats.ringFull++;
    return room;
}

/// espnowFillCfgChunk() for a CFG frame, out of line: one copy of the
/// framing for both answers the callback gives.
static int __attribute__((noinline)) cfgFrame(CfgChunkMsg& m, uint8_t nodeId, uint16_t rev,
                                              const char* doc, uint16_t total, uint16_t offset) {
    return espnowFillCfgChunk(m, EN_MSG_CFG, nodeId, rev, doc, total, offset);
}

/// CFG_GET: one slice of the rendered desired config, straight back (§5).
/// The node is awake and asking in a loop, max(ack window, 50 ms) per slice;
/// this is a memcpy and a send. When there is nothing newer than what the
/// node has — or nothing rendered to send — a CFG with total 0 says "up to
/// date" so it stops asking. A node asking with haveRev at the desired rev
/// already runs it (its CFG_ACK was lost): it is recorded as applied, through
/// the tick, as the CFG_ACK it will also repeat.
static void answerCfgGet(const uint8_t* mac, const uint8_t* data) {
    CfgGetMsg g;
    memcpy(&g, data, sizeof(g));
    CfgChunkMsg m;
    int  n       = -1;
    bool applied = false;
    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = slotFor(mac, g.nodeId);
    if (idx >= 0) {
        const uint16_t want  = s_cfgHave[idx] ? s_cfgRev[idx] : 0;
        const bool     slice = s_cfgDoc[idx] && !ncr::revAtOrPast(g.haveRev, s_cfgDocRev[idx]);
        if (!slice) {
            applied = s_cfgPend[idx] && ncr::revAtOrPast(g.haveRev, want);
            if (applied) s_cfgPend[idx] = false;
        }
        n = slice ? cfgFrame(m, g.nodeId, s_cfgDocRev[idx], s_cfgDoc[idx], s_cfgDocLen[idx],
                             g.offset)
                  : cfgFrame(m, g.nodeId, ncr::revAtOrPast(g.haveRev, want) ? g.haveRev : want,
                             nullptr, 0, 0);
    }
    taskEXIT_CRITICAL(&s_nodeMux);
    if (n > 0) esp_now_send(mac, (const uint8_t*)&m, (size_t)n);
    if (applied) {
        CfgAckMsg a;
        espnowFillCfgAck(a, g.nodeId, g.haveRev, EN_CFG_OK, nullptr, nullptr);
        ringPush(mac, EN_MSG_CFG_ACK, &a, (int)sizeof(a));
    }
}

/// CFG_REPORT: reassemble; on the last slice answer (CFG, total 0) while the
/// node is still listening, and leave the document for the tick to store. A
/// LOCAL report is told the rev it is adopted at; any other (the one after a
/// boot) is told its own rev back — what the store records it as running
/// (it is never adopted as a local edit, and a node behind the desired rev
/// stays pending and fetches). The answer is what stops the node reporting
/// again (§5).
///
/// The rev is worked out HERE, from the mirrored desired rev, with the same
/// ncr::planReport() the store then keeps to — so the answer does not wait
/// for a flash write. `local` is read with a string search rather than a JSON
/// parse: the node writes compact JSON with the codec, so a local edit is
/// exactly `"local":true`, and no value in the document can contain a quote.
static void feedCfgReport(const uint8_t* mac, const uint8_t* data, int len) {
    if (s_reportReady) return;                  // the tick has not taken the last one
    CfgChunkMsg c;
    memcpy(&c, data, (size_t)len);
    if (c.total == 0) return;                   // the "adopted" form is ours to send

    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = slotFor(mac, c.nodeId);
    taskEXIT_CRITICAL(&s_nodeMux);
    if (idx < 0) return;
    const uint32_t now = millis();
    if (espnowCfgHeld(s_asm, c, now - s_asmMs)) return;   // another node's, in progress
    const EnCfgFeed fed = espnowCfgFeed(s_asm, c);
    if (fed == EN_CFG_FEED_IGNORED) return;
    s_asmMs = now;
    if (fed != EN_CFG_FEED_DONE) return;

    const bool local = strstr(s_asm.doc, "\"local\":true") != nullptr;
    uint32_t   h     = 2166136261u ^ s_asm.rev;             // FNV-1a
    for (uint16_t i = 0; i < s_asm.total; i++) h = (h ^ (uint8_t)s_asm.doc[i]) * 16777619u;
    if (!h) h = 1;

    bool     repeat = false;
    uint16_t told   = 0;
    taskENTER_CRITICAL(&s_nodeMux);
    if (local && s_repHash[idx] == h) {
        repeat = true;
        told   = s_repRev[idx];
    } else {
        s_reportPlan = ncr::planReport(s_cfgHave[idx], s_cfgRev[idx], s_asm.rev, local);
        told         = ncr::reportAnswerRev(s_reportPlan, s_asm.rev, local);
        if (local) { s_repHash[idx] = h; s_repRev[idx] = told; }
    }
    taskEXIT_CRITICAL(&s_nodeMux);

    if (repeat) espnowCfgReset(s_asm);          // adopted already: nothing to store
    else        s_reportReady = true;
    CfgChunkMsg m;
    const int n = cfgFrame(m, c.nodeId, told, nullptr, 0, 0);
    if (n > 0) esp_now_send(mac, (const uint8_t*)&m, (size_t)n);
}

/// FW_GET (§4.2): one slice straight from a RAM window, like a CFG_GET — the
/// node is awake and asking in a loop. A slice not in a window is not
/// answered: the tick is asked to load it, and the node asks again. Size 0
/// tells a node that is no longer a target (or asks for an image that was
/// replaced) to stop and forget; EN_FW_BUSY one that has to wait its turn.
static void answerFwGet(const uint8_t* mac, const uint8_t* data) {
    FwGetMsg g;
    memcpy(&g, data, sizeof(g));
    taskENTER_CRITICAL(&s_nodeMux);
    const int     idx = slotFor(mac, g.nodeId);
    const uint8_t st  = idx >= 0 ? s_fwSt[idx] : (uint8_t)nfr::ST_NONE;
    taskEXIT_CRITICAL(&s_nodeMux);
    if (idx < 0) return;

    FwChunkMsg     m;
    int            n   = -1;
    const uint32_t now = millis();
    taskENTER_CRITICAL(&s_fwMux);
    const NodeFwImage& im = s_fwImg;
    if (!im.size || !nfr::isOpen(st) || (g.imgId != EN_FW_ANY && g.imgId != im.imgId)) {
        n = espnowFillFwChunk(m, g.nodeId, 0, 0, 0, 0, 0, 0, nullptr, 0);
    } else if (nfr::busyFor(s_fwOwner, now - s_fwLastMs, g.nodeId)) {
        n = espnowFillFwChunk(m, g.nodeId, im.imgId, im.size, 0, im.minMv, im.attempt,
                              EN_FW_BUSY, nullptr, 0);
    } else {
        s_fwOwner  = g.nodeId;
        s_fwLastMs = now;
        // EN_FW_ANY is answered with the identity and the slice at 0 (§4.2).
        const uint32_t off = g.imgId == EN_FW_ANY ? 0 : g.offset;
        uint8_t len = 0;
        const int w = nfr::lookup(s_fwServe, off, im.size, len);
        if (w >= 0 && s_fwBuf)
            n = espnowFillFwChunk(m, g.nodeId, im.imgId, im.size, off, im.minMv, im.attempt, 0,
                                  s_fwBuf + w * nfr::WIN + (off - s_fwServe.w[w].base), len);
        if (g.imgId != EN_FW_ANY) { s_fwProgOff = off; s_fwProg = true; }
    }
    taskEXIT_CRITICAL(&s_fwMux);
    if (n > 0) esp_now_send(mac, (const uint8_t*)&m, (size_t)n);
}

#if ESP_IDF_VERSION_MAJOR >= 5
// Arduino core 3.x / IDF 5 replaced the bare MAC with a struct that also
// carries the signal strength. This firmware pins core 2.0.17, so this branch
// is compiled only by the core-3 probe environment — it is here so that
// migrating is a rebuild rather than a debugging session.
static void onRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    const uint8_t* mac = info ? info->src_addr : nullptr;
    const int      rssi = (info && info->rx_ctrl) ? info->rx_ctrl->rssi : 0;
#else
static void onRecv(const uint8_t* mac, const uint8_t* data, int len) {
    // IDF 4.4 hands the callback no signal information at all. Left at zero
    // rather than filled with a guess: EspNowNode::rssi reading 0 means "this
    // build cannot tell you", which is true.
    const int rssi = 0;
#endif
    if (!mac) return;

    uint8_t type = 0;
    if (!espnowValidate(data, len, type)) { s_stats.malformed++; return; }

    if (type == EN_MSG_DISCOVER) {
        s_stats.discoverSeen++;
        // Parked, not verified: the HMAC is tens of microseconds of SHA-256
        // and this is the WiFi task. The tick does the arithmetic.
        if (!s_pendingValid) {
            memcpy(&s_pendingDiscover, data, sizeof(s_pendingDiscover));
            memcpy(s_pendingMac, mac, 6);
            s_pendingValid = true;
        }
        return;
    }
    if (type == EN_MSG_CFG_GET)    { answerCfgGet(mac, data); return; }
    if (type == EN_MSG_CFG_REPORT) { feedCfgReport(mac, data, len); return; }
    if (type == EN_MSG_FW_GET)     { answerFwGet(mac, data); return; }
    if (type != EN_MSG_DATA && type != EN_MSG_DATA2 && type != EN_MSG_CFG_ACK &&
        type != EN_MSG_FW_DONE) {
        // ACK, WELCOME and CFG are ours to send, not to receive. A collector
        // hearing one is either talking to itself or hearing a second
        // collector; there is nothing useful to do with it either way.
        return;
    }

    // QUEUE FIRST, ACK SECOND, and the order is the whole point.
    //
    // The ACK is what tells the node its report landed; on receiving one the
    // node clears the samples it was carrying — up to fifteen of them, an
    // outage's worth. Acknowledging before the enqueue meant a ring-full drop
    // still said "landed", and the node then threw away readings that had
    // reached no further than this function. A silent hole in the record,
    // visible only as a ringFull counter nobody was watching.
    //
    // Unacknowledged, the node keeps its buffer and brings the samples again
    // on its next wake, which is the right trade: a lost reading cannot be
    // recovered and a repeated one can be lived with.
    //
    // BUT IT IS NOT FREE, and an earlier version of this comment said it was.
    // espnowSeqCheck() drops a repeated SEQUENCE NUMBER, and the node does not
    // repeat one — main.cpp increments s_seq on the unacknowledged path too,
    // then re-sends the buffered samples inside a later frame alongside newer
    // ones. So the retransmission is not a duplicate frame the collector could
    // recognise; it is a new frame whose contents overlap.
    //
    // What that costs: samples from a frame that landed but whose ACK was lost
    // in the air are stored twice. The trend grid buckets by the reading's own
    // timestamp, so a repeat lands in the hour it belongs to and overwrites
    // rather than double-counting; the CSV gets two rows with the same stamp.
    // Deduplicating properly needs per-sample identity rather than per-frame,
    // which the wire format does not carry today.
    // A number the table gives to another board: nothing of it is kept, and
    // the ACK tells the sender to pair again. A frame accepted by number alone
    // let anything in range write one node's readings, and move its sequence
    // on so that its own next frames were dropped as old.
    if (type == EN_MSG_DATA || type == EN_MSG_DATA2) {
        taskENTER_CRITICAL(&s_nodeMux);
        const bool foreign = s_nodes.byId(data[3]) && slotFor(mac, data[3]) < 0;
        taskEXIT_CRITICAL(&s_nodeMux);
        if (foreign) {
            s_stats.unknownNode++;
            sendAck(mac, data[3], enRdU16(data + 4));
            return;
        }
    }

    if (!ringPush(mac, type, data, len)) return;

    // A CFG_ACK or FW_DONE is not acknowledged: the node sends it and goes
    // back to sleep (or restarts into the new image).
    if (type == EN_MSG_CFG_ACK || type == EN_MSG_FW_DONE) return;

    // Safely outside the spinlock, and only now that the frame is somewhere
    // the tick will find it. DATA2 shares DATA's header, so nodeId and seq are
    // at the same offsets in both.
    sendAck(mac, data[3], enRdU16(data + 4));

    if (rssi) {
        taskENTER_CRITICAL(&s_nodeMux);
        EspNowNode* n = s_nodes.byMac(mac);
        if (n) n->rssi = (int8_t)rssi;
        taskEXIT_CRITICAL(&s_nodeMux);
    }
}

// ---------------------------------------------------------------------------
// The tick — ordinary task
// ---------------------------------------------------------------------------

/// Verify and complete a parked handshake. Returns true if a node was added.
static bool servicePendingDiscover() {
    if (!s_pendingValid) return false;

    DiscoverMsg d;
    uint8_t     mac[6];
    memcpy(&d, &s_pendingDiscover, sizeof(d));
    memcpy(mac, s_pendingMac, 6);
    s_pendingValid = false;      // released before the work, so a retry can park

    // Outside a pairing window, a node the table already holds is still
    // answered (docs/NODE_CONFIG.md §4.6): a node that slept through a network
    // handover, or whose router changed channel, finds the collector again on
    // its own sweep instead of waiting for somebody to press Pair. It is not
    // new trust — the MAC was adopted once already, and the tag below must
    // still verify — and it never takes a slot.
    if (!espnowPairingActive()) {
        taskENTER_CRITICAL(&s_nodeMux);
        const bool known = s_nodes.byMac(mac) != nullptr;
        taskEXIT_CRITICAL(&s_nodeMux);
        if (!known) return false;
    }

    // Verified with the shared helper, against exactly the region the node
    // signed with the same one. Two implementations of this is how a node
    // pairs with nothing while both sides look correct in isolation.
    if (!espnowVerifyTag((const uint8_t*)ESPNOW_LMK, (const uint8_t*)&d,
                         EN_DISCOVER_SIGNED_LEN, d.tag)) {
        s_stats.discoverBadSig++;
        return false;
    }

    uint8_t  assigned = 0;
    uint16_t interval = ESPNOW_DEFAULT_INTERVAL_S;
    taskENTER_CRITICAL(&s_nodeMux);
    // Reuse the slot this MAC already holds, so re-pairing a node the
    // collector already knows does not consume a second id.
    const EspNowNode* n = s_nodes.byMac(mac);
    const bool added = n == nullptr;
    if (!n) {
        for (uint8_t id = 1; id < 255 && !n; id++)
            if (!s_nodes.byId(id))
                n = s_nodes.add(mac, id, nullptr, ESPNOW_DEFAULT_INTERVAL_S);
    }
    if (n) { assigned = n->nodeId; interval = n->intervalS; }
    taskEXIT_CRITICAL(&s_nodeMux);

    if (!assigned) {
        Log.println("[ESPNOW] pairing refused: node table is full");
        return false;
    }

    // The driver holds fewer encrypted peers than the table has slots. Asked
    // BEFORE the WELCOME: sent to a node that then gets no peer, it left that
    // node sure it was paired and transmitting into nothing.
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_num_t pn = {};
        if (esp_now_get_peer_num(&pn) == ESP_OK && pn.encrypt_num >= ESPNOW_ENCRYPT_PEERS) {
            Log.printf("[ESPNOW] pairing refused: the radio holds %d encrypted nodes at most\n",
                       ESPNOW_ENCRYPT_PEERS);
            if (added) {
                taskENTER_CRITICAL(&s_nodeMux);
                s_nodes.remove(assigned);
                taskEXIT_CRITICAL(&s_nodeMux);
            }
            return false;
        }
    }

    WelcomeMsg w{};
    // The node's OWN interval, not the default. Re-pairing a node whose wake
    // period had been changed would otherwise hand it the default back while
    // the collector's table went on expecting the configured one — so the node
    // would report on one schedule and be judged offline against another.
    w.intervalS = interval;
    w.epoch     = nowEpoch();
    w.channel   = currentChannel();

    // Which access point to look for when the channel moves. BSSID is exact;
    // SSID is the fallback for a mesh that changes the BSSID under you.
    const uint8_t* bssid = WiFi.BSSID();
    if (bssid) memcpy(w.bssid, bssid, 6);
    strncpy(w.ssid, WiFi.SSID().c_str(), sizeof(w.ssid) - 1);

    if (!espnowSignWelcome(w, (const uint8_t*)ESPNOW_LMK, assigned, mac))
        return false;

    // BROADCAST, AND BEFORE THE PEER IS ADDED. Both matter. The node cannot
    // receive an encrypted frame from a collector it has not yet added as a
    // peer, and it cannot add one until this message tells it the collector's
    // MAC — there is no ordering that resolves that, so the reply goes out in
    // the clear, signed, addressed by the target field inside it.
    //
    // Adding the encrypted peer afterwards is what makes every subsequent
    // frame encrypted: once the peer exists with encrypt=true, sends to it
    // are, and this broadcast would not have been.
    static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    esp_now_send(BCAST, (const uint8_t*)&w, sizeof(w));

    if (!addPeer(mac)) return false;
    s_stats.paired++;
    s_dirty = true;
    s_cfgMirrorGen = 0;
    s_fwMirrorGen  = 0;
    Log.printf("[ESPNOW] paired node %u on channel %u\n", assigned, w.channel);
    return true;
}

/// Everything one frame implies for the node table, done under the lock.
///
/// Returns false when the frame should be dropped. On success `outId` holds
/// the node's pipeline id and `outSnap` a copy of the node — the caller needs
/// both AFTER releasing the lock, because RemoteIngest::put() takes a
/// spinlock of its own and nesting the two is how lock-ordering bugs are
/// born.
static bool acceptFrame(const RxFrame& f, char* outId, size_t outIdLen,
                        EspNowNode& outSnap) {
    bool ok = false;

    // DATA and DATA2 share the 12-byte header.
    Data2Header h;
    memcpy(&h, f.buf, sizeof(h));

    // The battery samples, gathered before the lock: DATA2 has to be walked
    // to find them, and a critical section is no place for a walk.
    uint16_t bMv[ESPNOW_MAX_SAMPLES];
    uint16_t bDt[ESPNOW_MAX_SAMPLES];
    int      nb = 0;
    if (f.type == EN_MSG_DATA) {
        const DataMsg* d = reinterpret_cast<const DataMsg*>(f.buf);
        for (uint8_t i = 0; i < h.count && i < ESPNOW_MAX_SAMPLES; i++) {
            EnvSample es;
            memcpy(&es, &d->s[i], sizeof(es));
            const float mv = enUnpackMv(es.vbat_mv);
            if (enIsAbsent(mv)) continue;
            bMv[nb] = (uint16_t)mv; bDt[nb++] = es.dt_s;
        }
    } else {
        Data2Header hh; Data2Cursor cur; Data2Sample smp;
        espnowData2Open(f.buf, f.len, hh, cur);
        while (nb < ESPNOW_MAX_SAMPLES && espnowData2Next(cur, smp)) {
            for (uint8_t k = 0; k < smp.n; k++) {
                const float v = smp.v[k].value;
                if (smp.v[k].metric != nodecfg::M_BATTERY_VOLTAGE || !(v > 0.0f && v < 65.0f))
                    continue;
                bMv[nb] = (uint16_t)(v * 1000.0f + 0.5f); bDt[nb++] = smp.dt_s;
                break;
            }
        }
    }

    // Filled under the lock, acted on after it is released: the log line writes
    // flash, which a critical section is the last place to do.
    bool    logSkew     = false;
    int32_t logSkewVal  = 0;
    char    logSkewId[sizeof(EspNowNode::id)] = {0};

    // Read once, out here. time() is a libc call that takes a lock of its own,
    // and the critical section below runs with interrupts off — the fewer
    // things reached from inside it, the better. It was already being called
    // in there for `base`; now it is called once, for both.
    const uint32_t ours = nowEpoch();

    taskENTER_CRITICAL(&s_nodeMux);
    EspNowNode* n = slotFor(f.mac, h.nodeId) >= 0 ? s_nodes.byId(h.nodeId) : nullptr;
    if (n) {
        const EspNowSeqVerdict v =
            espnowSeqCheck(n->haveSeq, n->lastSeq, h.seq, h.flags);
        if (v == EN_SEQ_DUPLICATE || v == EN_SEQ_STALE) {
            n->framesDropped++;
        } else {
            n->haveSeq    = true;
            n->lastSeq    = h.seq;
            n->lastSeenMs = millis();
            n->everSeen   = true;
            n->framesRx++;

            // How far this node's clock is from ours, when both sides have one.
            // The arithmetic and its two guards live in NodeTable.h, where the
            // host tests can reach them.
            int32_t skew = 0;
            if (espnowClockSkew(ours, h.epoch, skew)) {
                const int idx = s_nodes.indexOf(h.nodeId);
                if (idx >= 0) {
                    const int32_t mag = skew < 0 ? -skew : skew;
                    // Log on crossing the threshold, at most once an hour per
                    // node. Unsigned difference, so it stays right across the
                    // millis() wrap; the zero initial value makes the first
                    // offence log immediately rather than an hour into uptime.
                    if (mag >= (int32_t)ESPNOW_SKEW_WARN_S &&
                        (s_skewLoggedMs[idx] == 0 ||
                         (uint32_t)(millis() - s_skewLoggedMs[idx]) >= ESPNOW_SKEW_LOG_INTERVAL_MS)) {
                        s_skewLoggedMs[idx] = millis();
                        if (s_skewLoggedMs[idx] == 0) s_skewLoggedMs[idx] = 1;  // 0 means "never"
                        logSkew    = true;
                        logSkewVal = skew;
                        strncpy(logSkewId, n->id, sizeof(logSkewId) - 1);
                    }
                    s_skew[idx]     = skew;
                    s_haveSkew[idx] = true;
                }
            }

            const uint32_t base = espnowBaseEpoch(ours, h.epoch);
            for (int i = 0; i < nb; i++) {
                n->lastMv = bMv[i];
                const uint32_t ts = (base > bDt[i]) ? base - bDt[i] : base;
                batteryHistoryAdd(n->batt, ts, n->lastMv);
            }

            strncpy(outId, n->id, outIdLen - 1);
            outId[outIdLen - 1] = '\0';
            outSnap = *n;
            ok = true;
        }
    }
    taskEXIT_CRITICAL(&s_nodeMux);

    // A minute out is not a rounding error on a node that reports every minute:
    // it means either that the node has been running on its RC oscillator since
    // the last ACK it actually heard, or that the collector's own clock jumped.
    // Either way the backfill timestamps in that frame are a minute wrong, and
    // the only way anyone finds out is if it is written down — the serial
    // console is not attached to a device that is outdoors.
    if (logSkew) {
        Log.printf("[ESPNOW] node %s clock is %ld s %s\n",
                      logSkewId, (long)(logSkewVal < 0 ? -logSkewVal : logSkewVal),
                      logSkewVal > 0 ? "behind" : "ahead");
        eventLogPrintf("boot#%u  ESPNOW_SKEW  node=%s  skew=%+ld s",
                       (unsigned)bootCount, logSkewId, (long)logSkewVal);
    }

    if (!n) {
        s_stats.unknownNode++;
        // Worth a log line and not just a counter: this is what a node whose
        // collector was reflashed looks like, and the MAC is what you need to
        // pair it again.
        Log.printf("[ESPNOW] frame from unprovisioned node %u "
                      "(%02x:%02x:%02x:%02x:%02x:%02x)\n",
                      h.nodeId, f.mac[0], f.mac[1], f.mac[2],
                      f.mac[3], f.mac[4], f.mac[5]);
    } else if (!ok) {
        s_stats.replayed++;
    } else {
        s_stats.framesRx++;
    }
    return ok;
}

/// Hand one reading on: the newest sample of a frame to the mailbox, the
/// rest to the history queue. See the tick below for why the two differ.
static void landReading(const char* id, bool newest, const char* metric, float value,
                        const char* unit, uint32_t ts) {
    if (newest) {
        remoteIngest.put(id, metric, value, unit, ts);
    } else if (ts < 1000000000u) {
        // No clock anywhere — not on the node, not here — so a backdated
        // reading has no date to be filed under and putHistorical() would
        // refuse it. Counted separately from the overflow below, because the
        // two ask for opposite things: one wants a bigger queue, this one
        // wants NTP or an RTC.
        s_stats.historyNoClock++;
    } else {
        switch (remoteIngest.putHistoricalEx(id, metric, value, unit, ts)) {
        case RemoteIngest::HistPut::Shed:
            // The queue was full and shed its oldest entry to take this one.
            // Counted, because a backlog that keeps overflowing means the drain
            // is too slow for the burst size and that is a tuning fact, not a
            // mystery.
            s_stats.historyCollapsed++;
            break;
        case RemoteIngest::HistPut::Refused:
            // No slot for its pair: the mailbox is full of other metrics.
            s_stats.historyRefused++;
            break;
        case RemoteIngest::HistPut::Queued:
            break;
        }
    }
}

/// A CFG_ACK: the node applied a rev, or refused it and said why.
static void handleCfgAck(const RxFrame& f) {
    CfgAckMsg a;
    memcpy(&a, f.buf, sizeof(a));
    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = slotFor(f.mac, a.nodeId);
    taskEXIT_CRITICAL(&s_nodeMux);
    if (idx < 0) return;
    // Terminated inside their arrays — espnowValidate() refused anything else.
    nodeCfgEspnowAck(a.nodeId, a.rev, a.status == EN_CFG_OK, a.field, a.reason);
}

/// A completed CFG_REPORT, already answered from the callback: store it.
static void serviceCfgReport() {
    if (!s_reportReady) return;
    char     label[sizeof(EspNowNode::id)] = {0};
    uint16_t interval = 0;
    taskENTER_CRITICAL(&s_nodeMux);
    const EspNowNode* n = s_nodes.byId(s_asm.nodeId);
    if (n) { memcpy(label, n->id, sizeof(label) - 1); interval = n->intervalS; }
    taskEXIT_CRITICAL(&s_nodeMux);
    if (n) nodeCfgEspnowReport(s_asm.nodeId, s_asm.doc, s_asm.total, label, interval,
                               s_reportPlan);
    espnowCfgReset(s_asm);
    s_reportReady = false;
}

/// Refresh what the receive callback answers from — see the comment on
/// s_cfgDoc. Runs only when the store (or the table) has changed.
static void syncCfgMirrors() {
    const uint32_t gen = nodeCfgGeneration();
    if (gen == s_cfgMirrorGen) return;
    static uint32_t s_againMs = 0;          // millis()|1 to wait for, 0 = now
    if (s_againMs && (int32_t)(millis() - s_againMs) < 0) return;
    s_againMs = 0;
    bool again = false;
    for (int i = 0; i < EspNowNodeTable::CAP; i++) {
        taskENTER_CRITICAL(&s_nodeMux);
        const bool     used    = s_nodes.at(i).used;
        const uint8_t  id      = s_nodes.at(i).nodeId;
        const bool     haveDoc = s_cfgDoc[i] != nullptr;
        const uint16_t docRev  = s_cfgDocRev[i];
        taskEXIT_CRITICAL(&s_nodeMux);

        NodeCfgRadio r = { false, 0, 0, 0 };
        if (used && !nodeCfgRadioState(id, r)) { again = true; continue; }
        const bool send = r.have && ncr::shouldSend(r.status, r.rev, r.applied);
        const bool keep = send && haveDoc && docRev == r.rev;

        char*    doc = nullptr;
        uint16_t len = 0;
        if (send && !keep) {
            char* buf = (char*)malloc(EN_CFG_MAX_TOTAL + 1);
            // No heap for it now, or for the store's own scratch: the config
            // is still due, so come back rather than call it mirrored.
            bool retry = buf == nullptr;
            uint16_t rev = 0;
            const size_t n = buf ? nodeCfgRadioDoc(id, buf, EN_CFG_MAX_TOTAL + 1, rev, retry) : 0;
            if (retry) again = true;
            if (n && rev == r.rev) {
                char* fit = (char*)realloc(buf, n);
                doc = fit ? fit : buf;
                len = (uint16_t)n;
            } else {
                free(buf);
            }
        }

        char* old = nullptr;
        taskENTER_CRITICAL(&s_nodeMux);
        if (!keep) {
            old            = s_cfgDoc[i];
            s_cfgDoc[i]    = doc;
            s_cfgDocLen[i] = len;
            s_cfgDocRev[i] = r.rev;
        }
        s_cfgHave[i] = r.have;
        s_cfgRev[i]  = r.rev;
        s_cfgPend[i] = s_cfgDoc[i] != nullptr;
        taskEXIT_CRITICAL(&s_nodeMux);
        free(old);
    }
    if (!again) s_cfgMirrorGen = gen;
    else        s_againMs = (millis() + 1000) | 1;   // each try reads files
}

/// A FW_DONE (§4.3): the store maps it to a status. The transfer it ends is
/// released at once, so the next node need not wait out the idle timeout.
static void handleFwDone(const RxFrame& f) {
    FwDoneMsg d;
    memcpy(&d, f.buf, sizeof(d));
    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = slotFor(f.mac, d.nodeId);
    taskEXIT_CRITICAL(&s_nodeMux);
    if (idx < 0) return;
    taskENTER_CRITICAL(&s_fwMux);
    if (s_fwOwner == d.nodeId) s_fwLastMs = millis() - nfr::IDLE_MS;
    taskEXIT_CRITICAL(&s_fwMux);
    nodeFwEspnowDone(d.nodeId, d.imgId, d.status, d.attempt, d.value);
}

/// Refresh s_fwSt and s_fwImg when the store (or the table) has changed. A
/// new or deleted image empties the windows — they hold the old one's bytes.
static void syncFwMirrors() {
    const uint32_t gen = nodeFwGeneration();
    if (gen == s_fwMirrorGen) return;
    NodeFwImage im;
    if (!nodeFwImage(nodefw::KIND_ESPNOW_C3, im)) return;   // busy: next pass
    uint8_t st[EspNowNodeTable::CAP];
    for (int i = 0; i < EspNowNodeTable::CAP; i++) {
        taskENTER_CRITICAL(&s_nodeMux);
        const bool    used = s_nodes.at(i).used;
        const uint8_t id   = s_nodes.at(i).nodeId;
        taskEXIT_CRITICAL(&s_nodeMux);
        st[i] = used ? nodeFwRadioStatus(id) : (uint8_t)nfr::ST_NONE;
        if (st[i] == NODEFW_ST_BUSY) return;
    }
    taskENTER_CRITICAL(&s_nodeMux);
    memcpy(s_fwSt, st, sizeof(st));
    taskEXIT_CRITICAL(&s_nodeMux);
    taskENTER_CRITICAL(&s_fwMux);
    if (im.serial != s_fwImg.serial || !im.size) nfr::serveReset(s_fwServe);
    s_fwImg = im;
    taskEXIT_CRITICAL(&s_fwMux);
    s_fwMirrorGen = gen;
}

/// §4.2, the loop's half: drop an idle transfer, pass progress on, and load
/// the window the callback asked for.
static void serviceFw() {
    syncFwMirrors();
    uint8_t* drop  = nullptr;
    taskENTER_CRITICAL(&s_fwMux);
    if (s_fwOwner && millis() - s_fwLastMs >= nfr::IDLE_MS) {
        s_fwOwner = 0;
        drop      = s_fwBuf;
        s_fwBuf   = nullptr;
        nfr::serveReset(s_fwServe);
    }
    const bool     prog    = s_fwProg && s_fwOwner;
    const uint8_t  owner   = s_fwOwner;
    const uint32_t off     = s_fwProgOff;
    const uint32_t imgId   = s_fwImg.imgId;
    const bool     needBuf = s_fwServe.req && !s_fwBuf;
    s_fwProg = false;
    taskEXIT_CRITICAL(&s_fwMux);
    free(drop);
    if (prog) nodeFwEspnowGet(owner, imgId, off);

    if (needBuf) {
        uint8_t* b = (uint8_t*)malloc(2 * nfr::WIN);
        if (!b) return;                      // the node asks again; so do we
        taskENTER_CRITICAL(&s_fwMux);
        if (!s_fwBuf) { s_fwBuf = b; b = nullptr; }
        taskEXIT_CRITICAL(&s_fwMux);
        free(b);
    }
    uint8_t  w  = 0;
    uint32_t at = 0;
    taskENTER_CRITICAL(&s_fwMux);
    const bool     load   = s_fwBuf && nfr::take(s_fwServe, w, at);
    uint8_t* const buf    = s_fwBuf;
    const uint32_t serial = s_fwImg.serial, size = s_fwImg.size;
    taskEXIT_CRITICAL(&s_fwMux);
    if (!load) return;
    // The window is empty while it is read (take()), so the callback cannot
    // answer from half-written bytes; and only this function frees the buffer.
    const int n = nodeFwRead(nodefw::KIND_ESPNOW_C3, serial, at, buf + w * nfr::WIN,
                             nfr::loadLen(at, size));
    taskENTER_CRITICAL(&s_fwMux);
    nfr::loaded(s_fwServe, w, n > 0 ? (uint32_t)n : 0);
    taskEXIT_CRITICAL(&s_fwMux);
}

void espnowIngestTick() {
    if (!s_up) return;

    servicePendingDiscover();
    serviceCfgReport();

    for (;;) {
        RxFrame f;
        taskENTER_CRITICAL(&s_ringMux);
        if (s_ringHead == s_ringTail) { taskEXIT_CRITICAL(&s_ringMux); break; }
        f = s_ring[s_ringHead];
        s_ringHead = (s_ringHead + 1) % RX_RING;
        taskEXIT_CRITICAL(&s_ringMux);

        if (f.type == EN_MSG_CFG_ACK) { handleCfgAck(f); continue; }
        if (f.type == EN_MSG_FW_DONE) { handleFwDone(f); continue; }

        char       id[sizeof(EspNowNode::id)];
        EspNowNode snap{};
        if (!acceptFrame(f, id, sizeof(id), snap)) continue;
        Data2Header h;                              // DATA's header too
        memcpy(&h, f.buf, sizeof(h));

        // The node's own clock is used when it has one, and it is load-bearing:
        // SensorManager stamps only a reading whose timestamp is zero, so what
        // is derived here is the time the reading is filed under. Zero when
        // neither side has a clock, which the history path below tests for.
        // One far from ours is not used: after an outage without an ACK the
        // node's oscillator can be minutes out, and its current reading would
        // be filed as history — or in the future (espnowBaseEpoch).
        const uint32_t base = espnowBaseEpoch(nowEpoch(), h.epoch);

        // WHERE EACH SAMPLE GOES
        //
        // The newest goes through RemoteIngest::put() — the mailbox slot, the
        // live value, overwritten by whatever comes next. That is what the
        // dashboard reads.
        //
        // Everything the node buffered through an outage goes through
        // putHistorical() instead, which queues rather than overwrites. Fed
        // through put() they would have collapsed into the one slot and
        // fourteen of fifteen readings would have been lost microseconds after
        // arriving — which is what this code did until the timestamps were
        // made authoritative end to end.
        //
        // Their timestamps are the node's own and survive: SensorManager only
        // stamps a reading whose timestamp is zero, and ProcessingTask keeps
        // backfilled readings out of the live ring and out of alert
        // evaluation while still folding them into storage and the trend grid.
        const uint8_t newest = (uint8_t)(h.count - 1);

        if (f.type == EN_MSG_DATA) {
            DataMsg msg;
            espnowDecodeData(f.buf, f.len, msg);
            for (uint8_t i = 0; i < msg.count && i < ESPNOW_MAX_SAMPLES; i++) {
                const EnvSample& s = msg.s[i];
                const uint32_t ts = (base > s.dt_s) ? base - s.dt_s : base;
                EspNowMetric m[EN_MAX_SAMPLE_METRICS];
                const int cnt = espnowExpandSample(s, m, EN_MAX_SAMPLE_METRICS);
                for (int k = 0; k < cnt; k++)
                    landReading(id, i == newest, m[k].metric, m[k].value, m[k].unit, ts);
            }
        } else {
            // DATA2 (§5): each value names its metric by catalogue id, and a
            // probe by its ordinal — named by the store, through the config
            // the node last reported, or the default probe_temp[_N] before it
            // has. (There, not here: the store's copy of the catalogue and its
            // string helpers is the one that is linked.)
            Data2Header hh;
            Data2Cursor cur;
            Data2Sample smp;
            espnowData2Open(f.buf, f.len, hh, cur);
            for (uint8_t i = 0; espnowData2Next(cur, smp); i++) {
                const uint32_t ts = (base > smp.dt_s) ? base - smp.dt_s : base;
                ncr::NamedValue nv[EN_DATA2_MAX_VALUES];
                const int cnt = nodeCfgData2Named(h.nodeId, smp, nv, EN_DATA2_MAX_VALUES);
                for (int k = 0; k < cnt; k++)
                    landReading(id, i == newest, nv[k].name, nv[k].value, nv[k].unit, ts);
            }
        }

        // The two figures the collector derives rather than receives,
        // recomputed from the history the samples above just extended.
        // Emitted here rather than per-sample because they are properties of
        // the node, not of any one reading.
        EspNowMetric d[EN_MAX_NODE_METRICS];
        const int dn = espnowBatteryMetrics(snap, d, EN_MAX_NODE_METRICS);
        for (int k = 0; k < dn; k++)
            remoteIngest.put(id, d[k].metric, d[k].value, d[k].unit, base);
    }

    // Persist on a provisioning change, and once a day so a reboot does not
    // cost the battery history. Not per frame: that would be a flash write a
    // minute per node, which is how a partition gets worn out.
    // s_lastDay advances only on a write that HAPPENED. It used to be set
    // first, which quietly turned the retry off: saveNodes() can return early
    // on its 60 s backoff, and on the daily path s_dirty is false, so nothing
    // would have brought the tick back. One skipped write and that day's
    // battery minima were gone — the history that takes five days to rebuild
    // before batteryDaysLeft() will answer at all.
    const uint32_t today = nowEpoch() / 86400u;
    if (s_dirty || (today != 0 && today != s_lastDay && s_nodes.count() > 0)) {
        if (saveNodes()) s_lastDay = today;
    }

    syncCfgMirrors();
    serviceFw();
}

// ---------------------------------------------------------------------------
// Lifecycle and accessors
// ---------------------------------------------------------------------------

bool espnowIngestBegin() {
    if (s_up) return true;

    // The radio has to be a station before ESP-NOW can ride it. This does not
    // start a connection — that is WiFiManager's job — it refuses to proceed
    // only if the interface is not there at all.
    if (WiFi.getMode() == WIFI_OFF) {
        Log.println("[ESPNOW] WiFi is off — not starting");
        return false;
    }

    // First, because it is the step that can ask to be called again.
    if (!loadNodes()) return false;

    // MODEM SLEEP OFF, SAID OUT LOUD RATHER THAN ASSUMED.
    //
    // WIFI_PS_MIN_MODEM breaks ESP-NOW unicast while leaving broadcast
    // working, which is the failure this whole file's header warns about:
    // pairing succeeds, the node reports for years, and not one reading ever
    // arrives.
    //
    // modemSleepAllowed() in the sketch stops US from ENABLING it. That is
    // not the same as it being off: the Arduino-ESP32 default for a connected
    // station is WIFI_PS_MIN_MODEM, and nothing was ever turning it back off.
    // So the documented failure was not an edge case somebody might configure
    // their way into — it was the state the collector booted in.
    //
    // The node has always done this in linkBegin(). The collector now does the
    // same thing at the same point, and here rather than in the sketch because
    // this is the feature that requires it: a WiFi reconnect elsewhere cannot
    // quietly undo a decision made next to the radio that depends on it.
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK)
        Log.println("[ESPNOW] could not turn modem sleep off — "
                       "unicast may not arrive");

    if (esp_now_init() != ESP_OK) {
        Log.println("[ESPNOW] esp_now_init() failed");
        return false;
    }
    if (esp_now_set_pmk((const uint8_t*)ESPNOW_PMK) != ESP_OK)
        Log.println("[ESPNOW] set_pmk() failed");

    esp_now_register_recv_cb(onRecv);
    addBroadcastPeer();

    {
        // Read-only open. A namespace that has never been written does not
        // exist, and begin() returns false for it — which is the ordinary
        // first-boot case, not an error: s_offlineIntervals stays 0 and
        // espnowGetOfflineIntervals() answers with the compile-time default.
        Preferences prefs;
        if (prefs.begin(ESPNOW_NVS_NS, true)) {
            const uint8_t stored = prefs.getUChar(ESPNOW_NVS_OFFLINE_IV, 0);
            prefs.end();
            // Validated on the way IN as well as on the way out. A value
            // written by an older build, or by anything else that touched this
            // namespace, must not be able to put the table in a state where
            // every node reads offline.
            s_offlineIntervals =
                (stored == 0 || (stored >= ESPNOW_OFFLINE_INTERVALS_MIN &&
                                 stored <= ESPNOW_OFFLINE_INTERVALS_MAX))
                ? stored : 0;
        }
    }
    for (int i = 0; i < EspNowNodeTable::CAP; i++) {
        const EspNowNode& n = s_nodes.at(i);
        if (n.used) addPeer(n.mac);
    }

    // A collector that knows no nodes listens for one. See the comment on
    // ESPNOW_BOOT_PAIRING_S: this is the entire provisioning interface until
    // there is a button for it.
    if (s_nodes.count() == 0) espnowBeginPairing(ESPNOW_BOOT_PAIRING_S);

    s_up = true;
    Log.printf("[ESPNOW] up on channel %u, %d node(s)%s\n",
                  currentChannel(), s_nodes.count(),
                  espnowPairingActive() ? ", pairing open" : "");

    // Said out loud, because of what this particular default costs. The LMK is
    // both the link's encryption key and the only thing a DISCOVER tag proves
    // possession of — and a collector that knows no nodes opens a pairing
    // window by itself at boot (above). So a build that never passed
    // -DESPNOW_LMK will adopt a node from anyone in radio range who has read
    // this repository. Not refused, for the same reason the ingest token is
    // not: a deployed pair of devices sharing the default must keep talking
    // until their owner rebuilds both.
    if (memcmp(ESPNOW_LMK, "change-this-key!", 16) == 0) {
        Log.println("[ESPNOW] WARNING: ESPNOW_LMK is the built-in default — "
                       "any node within range can pair. Rebuild collector AND "
                       "nodes with -DESPNOW_LMK='\"16-byte-secret!\"'.");
    }
    return true;
}

void espnowBeginPairing(uint32_t seconds) {
    s_pairUntilMs = millis() + seconds * 1000u;
    if (s_pairUntilMs == 0) s_pairUntilMs = 1;   // 0 is the "never opened" marker
    Log.printf("[ESPNOW] pairing window open for %us\n", (unsigned)seconds);
}

bool espnowPairingActive() {
    if (s_pairUntilMs == 0) return false;
    // Signed difference, so the comparison stays correct across the millis()
    // wrap: a window opened just before it must not read as already expired.
    return (int32_t)(s_pairUntilMs - millis()) > 0;
}

// Either both halves take, or neither does.
//
// This used to mutate the table and then add the radio peer, so a peer that
// could not be added left the table already changed: a rename applied in RAM,
// s_dirty never set so it was never written, and the API returning an error
// over the top of it. The page then showed the new name until the next reboot
// showed the old one.
//
// The peer goes first now, because it is the half that can fail for reasons
// outside this table — the driver's peer list is a fixed twenty slots. And if
// the table refuses afterwards, a peer this call created is taken back out;
// one that was already there is left alone, since renaming an existing node
// must not cost it its peer.
bool espnowAddNode(const uint8_t mac[6], uint8_t nodeId, const char* label,
                   uint16_t intervalS) {
    const bool peerExisted = s_up && esp_now_is_peer_exist(mac);
    if (s_up && !addPeer(mac)) return false;

    char was[sizeof(EspNowNode::id)] = {0}, now[sizeof(EspNowNode::id)] = {0};
    taskENTER_CRITICAL(&s_nodeMux);
    if (const EspNowNode* o = s_nodes.byId(nodeId))
        if (memcmp(o->mac, mac, 6) == 0) memcpy(was, o->id, sizeof(was));
    const EspNowNode* a = s_nodes.add(mac, nodeId, label, intervalS);
    const bool ok = a != nullptr;
    if (a) memcpy(now, a->id, sizeof(now));
    // A slot is reused, so whatever the previous occupant's clock was doing is
    // not this node's measurement. add() also returns the existing entry when
    // the node is merely being renamed — clearing there costs one report.
    if (ok) {
        const int idx = s_nodes.indexOf(nodeId);
        if (idx >= 0) {
            s_haveSkew[idx] = false; s_skew[idx] = 0; s_skewLoggedMs[idx] = 0;
            s_repHash[idx]  = 0;
        }
    }
    taskEXIT_CRITICAL(&s_nodeMux);

    if (!ok) {
        if (s_up && !peerExisted) esp_now_del_peer(mac);
        return false;
    }
    nodeCfgNoteRename(true, was, now);     // its sensor listens for the label
    s_dirty = true;
    s_cfgMirrorGen = 0;
    s_fwMirrorGen  = 0;
    return true;
}

bool espnowUpdateNode(uint8_t nodeId, const char* label, uint16_t intervalS) {
    uint8_t mac[6];
    bool    found = false, same = false;
    taskENTER_CRITICAL(&s_nodeMux);
    const EspNowNode* n = s_nodes.byId(nodeId);
    if (n) {
        found = true;
        memcpy(mac, n->mac, 6);
        same = (!label || strcmp(label, n->id) == 0) && n->intervalS == intervalS;
    }
    taskEXIT_CRITICAL(&s_nodeMux);
    if (!found) return false;
    if (same) return true;
    return espnowAddNode(mac, nodeId, label, intervalS);
}

bool espnowRemoveNode(uint8_t nodeId) {
    uint8_t mac[6];
    bool found = false;

    taskENTER_CRITICAL(&s_nodeMux);
    const EspNowNode* n = s_nodes.byId(nodeId);
    if (n) {
        memcpy(mac, n->mac, 6);
        // Before remove(), while the slot still answers to this node id.
        const int idx = s_nodes.indexOf(nodeId);
        if (idx >= 0) {
            s_haveSkew[idx] = false; s_skew[idx] = 0; s_skewLoggedMs[idx] = 0;
            s_repHash[idx]  = 0;
        }
        s_nodes.remove(nodeId);
        found = true;
    }
    taskEXIT_CRITICAL(&s_nodeMux);

    if (!found) return false;
    if (s_up) esp_now_del_peer(mac);
    s_dirty = true;
    s_cfgMirrorGen = 0;
    s_fwMirrorGen  = 0;
    return true;
}

int espnowCopyNodes(EspNowNode* out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    int n = 0;
    taskENTER_CRITICAL(&s_nodeMux);
    for (int i = 0; i < EspNowNodeTable::CAP && n < maxOut; i++)
        if (s_nodes.at(i).used) out[n++] = s_nodes.at(i);
    taskEXIT_CRITICAL(&s_nodeMux);
    return n;
}

bool espnowNodeSkew(uint8_t nodeId, int32_t& outSkewS) {
    bool have = false;
    // The index lookup and the read of the parallel array have to happen under
    // the same lock: a remove() between them would have this reading a slot
    // that now belongs to a different node, or to none.
    taskENTER_CRITICAL(&s_nodeMux);
    const int idx = s_nodes.indexOf(nodeId);
    if (idx >= 0 && s_haveSkew[idx]) { outSkewS = s_skew[idx]; have = true; }
    taskEXIT_CRITICAL(&s_nodeMux);
    return have;
}

bool espnowAnyBatteryWarn() {
    taskENTER_CRITICAL(&s_nodeMux);
    const bool warn = s_nodes.anyBatteryWarn();
    taskEXIT_CRITICAL(&s_nodeMux);
    return warn;
}

int espnowOfflineCount() {
    // Both reads happen BEFORE the critical section. Neither is expensive, but
    // a section that runs with interrupts disabled should contain the table
    // walk and nothing else.
    const uint32_t now = millis();
    const uint8_t  iv  = espnowGetOfflineIntervals();
    taskENTER_CRITICAL(&s_nodeMux);
    const int c = s_nodes.offlineCount(now, iv);
    taskEXIT_CRITICAL(&s_nodeMux);
    return c;
}

const EspNowIngestStats& espnowStats() { return s_stats; }

uint8_t espnowGetOfflineIntervals() {
    return s_offlineIntervals ? s_offlineIntervals : (uint8_t)ESPNOW_OFFLINE_INTERVALS;
}

bool espnowSetOfflineIntervals(uint8_t n) {
    // Range-checked HERE and not only at the web handler, because this is the
    // function that writes flash. One is a node marked offline by a single
    // lost frame, which 2.4 GHz produces routinely — the dashboard would
    // flicker. Above 60 the threshold exceeds an hour even at the shortest
    // wake period, by which point "offline" has stopped meaning anything.
    // 0 stays legal and means "use the built-in default".
    if (n != 0 && (n < ESPNOW_OFFLINE_INTERVALS_MIN || n > ESPNOW_OFFLINE_INTERVALS_MAX))
        return false;

    // THE LIVE VALUE CHANGES ONLY IF THE WRITE LANDS. Assigning first meant a
    // full or worn flash left the running threshold changed and the caller told
    // it had failed — so the dashboard behaved one way until the next reboot
    // and another way after it, with nothing on screen to explain either.
    const uint8_t previous = s_offlineIntervals;
    s_offlineIntervals = n;

    Preferences prefs;
    // The namespace and key are ESPNOW_NVS_NS / ESPNOW_NVS_OFFLINE_IV in the
    // header. Spelling them literally in two places is how the doc comment came
    // to name a key ("en_offline_iv") that does not exist.
    if (!prefs.begin(ESPNOW_NVS_NS, false)) {
        s_offlineIntervals = previous;
        Log.println("[ESPNOW] could not open NVS for the offline threshold");
        return false;
    }
    const bool ok = prefs.putUChar(ESPNOW_NVS_OFFLINE_IV, n) == sizeof(uint8_t);
    prefs.end();
    if (!ok) {
        s_offlineIntervals = previous;
        Log.println("[ESPNOW] could not persist the offline threshold");
    }
    return ok;
}

#endif  // FEATURE_ESPNOW_INGEST
