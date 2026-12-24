// ============================================================================
// src/sensors/RemoteIngest.h
//
// Mailbox for readings PUSHED to this device by remote sensor nodes.
//
// WHY A MAILBOX AND NOT A DIRECT PIPELINE WRITE
// ---------------------------------------------
// A node's HTTP POST lands on the AsyncTCP task. Writing straight into the
// pipeline from there would bypass everything SensorManager::tickFiltered()
// does on the way past — the read-interval cadence, the health accounting
// (hourly buckets, latency, overdue detection), the backfill test that keeps
// an outage's backlog out of the live view, the ReadingCache feed that
// HeaterModule and BME688Sensor read, and the per-sensor enable flag. It
// would also put a pipeline producer on a task that must never block.
//
// (It would not bypass calibration: CalibrationAxis is applied inside each
// plugin's own read path, not in the tick. Earlier wording here promised
// "the outlier/rate filters" as well — there are none in this firmware, and
// a reader should not size a node's validation on the assumption there are.)
//
// So an ingest POST only drops values in this table. A RemoteNodeSensor
// plugin instance drains its own node's slots on the normal sensor tick, and
// from there the reading is indistinguishable from a locally wired one: same
// filters, same ring buffer, same exporters, same dashboard.
//
// The cost is latency — a value waits up to one read_interval_ms before it
// enters the pipeline. That is the right trade for a weather node reporting
// every 30-60 s, and it is why put() keeps the newest value per metric
// rather than queueing: a node that posts faster than the collector ticks
// should overwrite, not backlog.
//
// THREAD SAFETY
// -------------
// Writers: the AsyncTCP task, inside the /api/ingest handler.
// Readers: SensorTask, inside RemoteNodeSensor::readAll().
//
// A portMUX spinlock, for the same reasons as ReadingCache: critical
// sections are a bounded scan of short string compares, it is safe across
// both cores, and nothing else is acquired while it is held, so it cannot
// join a lock-ordering cycle. Notably it must NOT be configMutex — readAll()
// runs inside tickFiltered(), which already holds it.
// ============================================================================
#pragma once

#include <Arduino.h>
#include "../core/SensorTypes.h"

class RemoteIngest {
public:
    /// Writes the spinlock's unlocked state at run time. See the note on
    /// `_mux` below: that is what keeps the global out of flash.
    RemoteIngest() { portMUX_INITIALIZE(&_mux); }

    // A node posts one metric set per interval. 48 slots hold four typical
    // nodes (a BME280 and a light or PM sensor each), or three at the full
    // twelve-metric budget plus an ESP-NOW node's battery, without making the
    // linear scan interesting. Slots are claimed first-come and never freed:
    // a node that stops reporting goes stale rather than surrendering its
    // slot to a newcomer, so a flapping node cannot evict a healthy one.
#ifndef REMOTE_MAX_ENTRIES
#  define REMOTE_MAX_ENTRIES 48
#endif
    static constexpr int MAX_ENTRIES        = REMOTE_MAX_ENTRIES;
    static constexpr int MAX_NODE_ID        = 17;   // matches SensorReading::sensorId
    static constexpr int MAX_METRIC         = 16;   // matches SensorReading::metric
    static constexpr int MAX_UNIT           = 12;   // matches SensorReading::unit

    /// Record one pushed metric for `nodeId`. Overwrites the previous value
    /// for the same (nodeId, metric) pair, otherwise claims a free slot.
    ///
    /// `ts` is honoured when it is real. SensorManager::tickFiltered() stamps
    /// a reading only when its timestamp is zero, so a node that knows when it
    /// measured keeps that time all the way to storage.
    ///
    /// For THIS path that rarely matters — the ESP8266 reference node has no
    /// clock and sends 0, and a live reading is current by definition. It
    /// matters for putHistorical() below, which is the path a node uses to
    /// hand over readings it buffered through an outage. Those are the ones
    /// whose times would otherwise all collapse onto the moment they arrived.
    ///
    /// Non-finite values are rejected so a garbage sample cannot poison a
    /// series or occupy the last free slot. Returns false when the table is
    /// full and the pair is not already present.
    bool put(const char* nodeId, const char* metric, float value,
             const char* unit, uint32_t ts);

    /// Record one metric that was measured EARLIER and is only arriving now.
    ///
    /// The difference from put() is the whole point: put() is a mailbox slot
    /// and overwrites, which is right for a node reporting faster than the
    /// collector ticks. It is wrong for a node that buffered fifteen readings
    /// through an outage and is handing them over — those are fifteen distinct
    /// measurements, and overwriting them into one slot loses fourteen.
    ///
    /// So these queue instead. `ts` is authoritative here and is NOT stamped
    /// over downstream: SensorManager keeps a timestamp a plugin supplied.
    /// A reading with no usable clock is refused rather than queued, because a
    /// backdated reading whose date is wrong is worse than a gap.
    ///
    /// Returns false when the queue is full, in which case the OLDEST entry is
    /// dropped to make room — losing the start of an outage beats losing the
    /// end of it, the same rule the node applies to its own buffer. Also false
    /// when the reading is refused (see putHistoricalEx()).
    bool putHistorical(const char* nodeId, const char* metric, float value,
                       const char* unit, uint32_t ts) {
        return putHistoricalEx(nodeId, metric, value, unit, ts) == HistPut::Queued;
    }

    /// What putHistorical() did with a reading. A queued reading names its
    /// (node, metric) by the pair's slot in the latest-value table, so a pair
    /// that has none and finds the table full is REFUSED, not queued: the
    /// caller must count it as lost, not as taken.
    enum class HistPut : uint8_t {
        Queued,    ///< taken
        Shed,      ///< taken; the oldest queued reading was dropped for it
        Refused,   ///< not taken: invalid, no clock, or no slot for its pair
    };
    HistPut putHistoricalEx(const char* nodeId, const char* metric, float value,
                            const char* unit, uint32_t ts);

    /// How many queued historical readings are still waiting to be drained.
    int historyPending() const;

    /// How many more the queue can take before it starts shedding.
    ///
    /// EXISTS SO A SENDER CAN BE TOLD TO WAIT. putHistorical() never refuses
    /// for want of queue room — it drops the oldest and takes the new one
    /// (it can refuse a pair with no slot in the table; HistPut::Refused), which is
    /// the only thing it can do for ESP-NOW, where the frame has already been
    /// received and the node is asleep by the time it is parsed.
    ///
    /// An HTTP node is the opposite case: it is still on the line, it has a
    /// buffer of its own that is three times this queue, and it will hold what
    /// this collector cannot take if only it is told. Shedding into a 64-slot
    /// queue what a 192-slot one is offering loses two thirds of an outage for
    /// no reason. /api/ingest reads this and stops accepting a batch at the
    /// point the queue fills, so the node keeps the remainder and offers it
    /// again as the drain makes room. Never negative.
    int historyRoom() const;

    // ── Who drains what ─────────────────────────────────────────────────────
    //
    // The history queue is shared and each node's own `remote` sensor empties
    // its part, so a node nobody listens for — new, or renamed while its
    // sensor kept the old name — used to fill it for good, and with it stop
    // every other HTTP node whose backlog had to go through it.

    /// A plugin starts / stops draining `nodeId`. Called once each per plugin.
    void listen(const char* nodeId);
    void unlisten(const char* nodeId);
    bool isHeard(const char* nodeId) const;

    /// How many historical readings `nodeId` may hand over now: 0 when nothing
    /// drains it, otherwise the free places — counting those held by nodes
    /// nobody drains, which are shed first — up to NODE_SHARE per node, so one
    /// node's outage leaves room for another's.
    int historyRoomFor(const char* nodeId) const;

    /// A node now posts under another name: what the mailbox holds of it
    /// follows, so the old name stops being listed as a silent node.
    void renameNode(const char* from, const char* to);

    /// Copy every metric held for `nodeId` into `out`, up to `maxOut`.
    /// Fills metric/value/unit/timestamp/quality only — SensorManager
    /// overwrites sensorId and sensorType from the plugin instance.
    ///
    /// Latest values come FIRST and queued history fills whatever room is
    /// left. That ordering is deliberate and not arbitrary: history drains a
    /// few readings per tick, so putting it first would leave the live
    /// dashboard showing nothing current until an outage's backlog had
    /// cleared — minutes of a frozen display to deliver readings nobody is
    /// waiting on. Behind the current value, it trickles in unnoticed.
    ///
    /// `staleAfterMs` marks entries older than that as QUALITY_ERROR
    /// instead of dropping them: a dashboard showing a stale outdoor
    /// temperature with an age is more useful than one showing a gap, and
    /// ProcessingTask is what decides whether an errored reading is stored.
    /// Pass 0 to disable the staleness check.
    /// NOT const, and that is the honest signature now: draining REMOVES the
    /// queued history it returns. It was const while the mailbox only ever
    /// copied out latest values; keeping the qualifier and making the members
    /// mutable would have hidden a real change of meaning behind a keyword.
    int drain(const char* nodeId, SensorReading* out, int maxOut,
              uint32_t staleAfterMs);

    /// drain()'s two halves, for a caller that puts something between them
    /// (RemoteNodeSensor's derived dew_point and iaq go after the live values
    /// and before the history). drainLatest() consumes nothing;
    /// drainHistory() removes what it returns.
    int drainLatest(const char* nodeId, SensorReading* out, int maxOut,
                    uint32_t staleAfterMs);
    int drainHistory(const char* nodeId, SensorReading* out, int maxOut);

    /// The age past which one mailbox value counts as stale: `staleAfterMs`,
    /// or two and a half times the gap at which that metric has been
    /// arriving when that is longer. A node may read a sensor far less often
    /// than it posts (a per-sensor interval_s, docs/NODE_CONFIG.md §1.1), and
    /// one node-wide limit would call a PM reading taken every 30 minutes
    /// dead between readings. The SHORTER of the last two gaps, so one outage
    /// does not stretch the limit for the next one (the one gap, while only
    /// one has been seen). 0 when staleAfterMs is 0.
    static uint32_t staleLimitMs(uint32_t staleAfterMs, uint32_t gapA, uint32_t gapB);

    /// millis() since the most recent put() for `nodeId`, or UINT32_MAX when
    /// the node has never reported. Used by the diagnostics endpoint and the
    /// Kindle dashboard to show "last seen".
    ///
    /// UINT32_MAX is a SENTINEL, not an age. A caller that passes it on to a
    /// display or an API without testing for it publishes 4,294,967,295 ms —
    /// forty-nine days — as though it were a measurement.
    uint32_t ageMsForNode(const char* nodeId) const;

    /// The node posted with nothing to report ("readings": [], docs/
    /// NODE_CONFIG.md §3): it is alive. Moves what ageMsForNode() answers
    /// for a node already in the table, and nothing else — its values keep
    /// the age they were measured at, so drain() still calls them stale.
    void touch(const char* nodeId);

    /// Number of distinct nodes that have reported at least once.
    int nodeCount() const;

    /// Writes the id of node `index` (0-based, in slot order) into `out`.
    /// Returns false when `index` is past the last known node.
    bool nodeIdAt(int index, char* out, size_t outLen) const;

    /// The latest value the mailbox holds for each of `nodeId`'s metrics.
    ///
    /// A READ, unlike drain(): nothing is consumed, no history is touched, and
    /// the sensor plugin that owns this node still receives every reading on
    /// its own tick. That is what makes it safe to call from a web handler.
    ///
    /// `staleAfterMs` is the age past which a value is reported as
    /// QUALITY_ERROR rather than QUALITY_GOOD — the same rule drain() applies,
    /// because a mailbox re-emits an entry that is never refilled and a dead
    /// node would otherwise read exactly like a live one. 0 means "do not
    /// judge", and every reading comes back QUALITY_GOOD.
    ///
    /// Returns how many readings were written, at most `maxOut`.
    int peekLatest(const char* nodeId, SensorReading* out, int maxOut,
                   uint32_t staleAfterMs = 0) const;

private:
    /// Queued historical readings, across all nodes.
    ///
    /// Sized for one node emptying a full buffer: fourteen samples of four
    /// metrics is fifty-six. Two nodes recovering at the same moment will drop
    /// the oldest of the two backlogs, which is the right thing to lose.
#ifndef REMOTE_HISTORY_SLOTS
#  define REMOTE_HISTORY_SLOTS 64
#endif
    static constexpr int MAX_HISTORY = REMOTE_HISTORY_SLOTS;
    static constexpr int NODE_SHARE  = MAX_HISTORY * 3 / 4;
    /// A full mailbox gives up the slots of a node that nobody drains and that
    /// has been silent this long, before it refuses a new pair.
    static constexpr uint32_t RECYCLE_MS = 3600000UL;
    static_assert(MAX_ENTRIES <= 255, "Hist::entry is a uint8_t");

    /// The node, metric and unit are the entry's (`_e[entry]`): a queued
    /// reading names its pair by index, as the compact ring does. With the
    /// three strings in every slot the queue was 64 × 56 B = 3.5 KB of RAM
    /// that held the same few names over and over; now 64 × 12 B.
    struct Hist {
        float    value;
        uint32_t ts;
        uint8_t  entry;
    };

    struct Entry {
        char     nodeId[MAX_NODE_ID];
        char     metric[MAX_METRIC];
        char     unit[MAX_UNIT];
        float    value;
        uint32_t ts;         // node-supplied epoch seconds, 0 = none
        uint32_t rxMillis;   // local millis() at receipt
        uint32_t seenMs;     // local millis() the node last posted at all
        uint32_t gapMs[2];   // the last two intervals between put()s, newest first
        bool     used;       // the pair holds this slot (a latest value, queued history, or both)
        bool     live;       // value/ts/rxMillis hold a latest value from put()
    };

    /// The slot for (nodeId, metric), claiming a free one when there is none.
    /// -1 when the table is full. Under _mux.
    int _slot(const char* nodeId, const char* metric);

    /// Copies the distinct node ids into `out` and returns how many. The
    /// spinlock covers only the linear copy; the O(n²) dedup runs after it
    /// is released.
    int _snapshotNodes(char (&out)[MAX_ENTRIES][MAX_NODE_ID]) const;

    /// Whether a plugin drains `nodeId`. Caller holds _mux.
    bool _heardLocked(const char* nodeId) const;

    // The nodes a `remote` sensor drains, one row per plugin. A row more than
    // the table holds sets _allHeard, which turns the distinction off rather
    // than treat a configured sensor's node as nobody's.
    static constexpr int MAX_LISTENERS = 16;
    char _listen[MAX_LISTENERS][MAX_NODE_ID] = {};
    bool _allHeard = false;

    Entry _e[MAX_ENTRIES] = {};
    Hist  _h[MAX_HISTORY] = {};
    int   _hHead = 0;      ///< next to drain
    int   _hCount = 0;     ///< occupied slots
    // NOT `= portMUX_INITIALIZER_UNLOCKED`. The unlocked state is not zero
    // (owner = 0xB33FFFFF), and one non-zero member makes the compiler emit
    // the WHOLE global as initialised data: every array above, stored in the
    // app image and copied to RAM at boot. The constructor writes it instead,
    // so the object stays in .bss and costs no flash at all.
    // tools/check_flash_trims.py fails the build if it drifts back.
    mutable portMUX_TYPE _mux;
};

extern RemoteIngest remoteIngest;
