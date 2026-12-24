#include "RemoteIngest.h"

// See TrendRing.cpp: the guard below needs setup.h, which RemoteIngest.h's
// include chain does not reach.
#include "../setup.h"

#ifdef FEATURE_REMOTE_NODES

#include <math.h>
#include <string.h>

RemoteIngest remoteIngest;

// Case-sensitive, bounded compare. Node ids and metric names come from a
// JSON body, so both sides are already length-clamped by the copy helpers.
static inline bool eq(const char* a, const char* b) {
    return strcmp(a, b) == 0;
}

static inline void copyClamped(char* dst, size_t dstLen, const char* src) {
    if (src == nullptr) { dst[0] = '\0'; return; }
    strncpy(dst, src, dstLen - 1);
    dst[dstLen - 1] = '\0';
}

bool RemoteIngest::_heardLocked(const char* nodeId) const {
    if (_allHeard) return true;
    for (int i = 0; i < MAX_LISTENERS; i++)
        if (_listen[i][0] && strncmp(_listen[i], nodeId, MAX_NODE_ID - 1) == 0) return true;
    return false;
}

void RemoteIngest::listen(const char* nodeId) {
    if (nodeId == nullptr || *nodeId == '\0') return;
    taskENTER_CRITICAL(&_mux);
    int i = 0;
    while (i < MAX_LISTENERS && _listen[i][0]) i++;
    if (i < MAX_LISTENERS) copyClamped(_listen[i], MAX_NODE_ID, nodeId);
    else                   _allHeard = true;
    taskEXIT_CRITICAL(&_mux);
}

void RemoteIngest::unlisten(const char* nodeId) {
    if (nodeId == nullptr || *nodeId == '\0') return;
    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_LISTENERS; i++)
        if (_listen[i][0] && strncmp(_listen[i], nodeId, MAX_NODE_ID - 1) == 0) {
            _listen[i][0] = '\0';          // one row: two plugins may share a node
            break;
        }
    taskEXIT_CRITICAL(&_mux);
}

bool RemoteIngest::isHeard(const char* nodeId) const {
    if (nodeId == nullptr) return false;
    taskENTER_CRITICAL(&_mux);
    const bool h = _heardLocked(nodeId);
    taskEXIT_CRITICAL(&_mux);
    return h;
}

int RemoteIngest::historyRoomFor(const char* nodeId) const {
    if (nodeId == nullptr) return 0;
    taskENTER_CRITICAL(&_mux);
    int room = 0;
    if (_heardLocked(nodeId)) {
        // Which mailbox slots belong to a node somebody drains, worked out
        // once per slot rather than once per queued reading.
        bool heard[MAX_ENTRIES], own[MAX_ENTRIES];
        for (int i = 0; i < MAX_ENTRIES; i++) {
            own[i]   = _e[i].used && strncmp(_e[i].nodeId, nodeId, MAX_NODE_ID - 1) == 0;
            heard[i] = own[i] || (_e[i].used && _heardLocked(_e[i].nodeId));
        }
        int held = 0, mine = 0;
        for (int k = 0; k < _hCount; k++) {
            const uint8_t e = _h[(_hHead + k) % MAX_HISTORY].entry;
            if (heard[e]) held++;
            if (own[e])   mine++;
        }
        room = MAX_HISTORY - held;
        if (room > NODE_SHARE - mine) room = NODE_SHARE - mine;
    }
    taskEXIT_CRITICAL(&_mux);
    return room > 0 ? room : 0;
}

void RemoteIngest::renameNode(const char* from, const char* to) {
    if (!from || !to || !*from || !*to || eq(from, to)) return;
    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (!_e[i].used || !eq(_e[i].nodeId, from)) continue;
        int j = 0;
        while (j < MAX_ENTRIES && !(_e[j].used && eq(_e[j].nodeId, to) &&
                                    eq(_e[j].metric, _e[i].metric))) j++;
        if (j == MAX_ENTRIES) { copyClamped(_e[i].nodeId, MAX_NODE_ID, to); continue; }
        // The new name already has this metric: its value is the newer one.
        for (int k = 0; k < _hCount; k++) {
            Hist& h = _h[(_hHead + k) % MAX_HISTORY];
            if (h.entry == i) h.entry = (uint8_t)j;
        }
        _e[i] = Entry();
    }
    taskEXIT_CRITICAL(&_mux);
}

int RemoteIngest::_slot(const char* nodeId, const char* metric) {
    int free = -1;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (!_e[i].used) {
            if (free < 0) free = i;      // remember the first hole, keep scanning
            continue;
        }
        // As stored: clamped. A name longer than its field compared in full
        // never matched its own slot and claimed a new one on every call.
        if (strncmp(_e[i].nodeId, nodeId, MAX_NODE_ID - 1) == 0 &&
            strncmp(_e[i].metric, metric, MAX_METRIC - 1) == 0) return i;
    }
    if (free < 0) {
        // Full: names that came and went (a renamed node, a removed sensor)
        // kept their slots until the next restart. Take one whose node nobody
        // drains, that has been silent for an hour and has no queued history.
        const uint32_t now = millis();
        for (int i = 0; i < MAX_ENTRIES && free < 0; i++) {
            if (now - _e[i].seenMs < RECYCLE_MS || _heardLocked(_e[i].nodeId)) continue;
            bool queued = false;
            for (int k = 0; k < _hCount && !queued; k++)
                queued = _h[(_hHead + k) % MAX_HISTORY].entry == i;
            if (!queued) free = i;
        }
    }
    if (free >= 0) {
        _e[free] = Entry();
        copyClamped(_e[free].nodeId, MAX_NODE_ID, nodeId);
        copyClamped(_e[free].metric, MAX_METRIC,  metric);
        _e[free].used = true;
    }
    return free;
}

bool RemoteIngest::put(const char* nodeId, const char* metric, float value,
                       const char* unit, uint32_t ts) {
    if (nodeId == nullptr || *nodeId == '\0') return false;
    if (metric == nullptr || *metric == '\0') return false;
    if (!isfinite(value))                     return false;

    const uint32_t now = millis();

    taskENTER_CRITICAL(&_mux);
    const int i = _slot(nodeId, metric);
    if (i >= 0) {
        Entry& e = _e[i];
        if (e.live) {
            e.gapMs[1] = e.gapMs[0];
            e.gapMs[0] = now - e.rxMillis;
        }
        e.value    = value;
        e.ts       = ts;
        e.rxMillis = now;
        e.seenMs   = now;
        e.live     = true;
        copyClamped(e.unit, MAX_UNIT, unit);
    }
    taskEXIT_CRITICAL(&_mux);

    return i >= 0;
}

RemoteIngest::HistPut RemoteIngest::putHistoricalEx(const char* nodeId, const char* metric,
                                                  float value, const char* unit, uint32_t ts) {
    if (nodeId == nullptr || *nodeId == '\0') return HistPut::Refused;
    if (metric == nullptr || *metric == '\0') return HistPut::Refused;
    if (!isfinite(value))                     return HistPut::Refused;
    // A backdated reading whose date is wrong is worse than a gap: it would be
    // filed under an hour it did not happen in and quietly corrupt the record
    // it was meant to complete.
    if (ts < 1000000000u)                     return HistPut::Refused;

    bool dropped = false;

    taskENTER_CRITICAL(&_mux);
    // The pair's slot names the reading. One claimed here holds no latest
    // value (live stays false) until the node's next put().
    const int e = _slot(nodeId, metric);
    if (e < 0) { taskEXIT_CRITICAL(&_mux); return HistPut::Refused; }
    if (!_e[e].live) copyClamped(_e[e].unit, MAX_UNIT, unit);
    if (_hCount >= MAX_HISTORY) {
        // Full. Drop the OLDEST — losing the start of an outage beats losing
        // the end of it, which is the same rule the node applies to its own
        // buffer, and for the same reason: the recent readings are the ones
        // that say what is happening now.
        //
        // The oldest of a node nobody drains, when there is one: that entry
        // would never leave the queue, and dropping another node's instead
        // loses a reading that would have.
        int victim = 0;
        for (int k = 0; k < _hCount; k++) {
            if (_heardLocked(_e[_h[(_hHead + k) % MAX_HISTORY].entry].nodeId)) continue;
            victim = k;
            break;
        }
        for (int k = victim; k > 0; k--)
            _h[(_hHead + k) % MAX_HISTORY] = _h[(_hHead + k - 1) % MAX_HISTORY];
        _hHead = (_hHead + 1) % MAX_HISTORY;
        _hCount--;
        dropped = true;
    }
    Hist& h = _h[(_hHead + _hCount) % MAX_HISTORY];
    h.value = value;
    h.ts    = ts;
    h.entry = (uint8_t)e;
    _hCount++;
    taskEXIT_CRITICAL(&_mux);

    return dropped ? HistPut::Shed : HistPut::Queued;
}

int RemoteIngest::historyPending() const {
    taskENTER_CRITICAL(&_mux);
    const int n = _hCount;
    taskEXIT_CRITICAL(&_mux);
    return n;
}

int RemoteIngest::historyRoom() const {
    taskENTER_CRITICAL(&_mux);
    const int n = MAX_HISTORY - _hCount;
    taskEXIT_CRITICAL(&_mux);
    return n > 0 ? n : 0;
}

uint32_t RemoteIngest::staleLimitMs(uint32_t staleAfterMs, uint32_t gapA, uint32_t gapB) {
    if (staleAfterMs == 0) return 0;
    if (gapA == 0) return staleAfterMs;                 // no gap seen yet
    // One gap seen: that one. Two: the shorter, so an outage between two
    // readings does not stretch the limit for the next.
    const uint32_t gap = (gapB == 0 || gapA < gapB) ? gapA : gapB;
    // A gap is at most interval_s (65535 s) in practice; cap the product so a
    // pathological one cannot wrap round to a short limit.
    const uint32_t lim = gap > 0x40000000u ? 0xFFFFFFFFu : gap / 2u * 5u;
    return lim > staleAfterMs ? lim : staleAfterMs;
}

int RemoteIngest::drain(const char* nodeId, SensorReading* out, int maxOut,
                        uint32_t staleAfterMs) {
    if (nodeId == nullptr || out == nullptr || maxOut <= 0) return 0;
    const int n = drainLatest(nodeId, out, maxOut, staleAfterMs);
    return n + drainHistory(nodeId, out + n, maxOut - n);
}

int RemoteIngest::drainLatest(const char* nodeId, SensorReading* out, int maxOut,
                              uint32_t staleAfterMs) {
    if (nodeId == nullptr || out == nullptr || maxOut <= 0) return 0;

    const uint32_t now = millis();
    int n = 0;

    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES && n < maxOut; i++) {
        if (!_e[i].live || !eq(_e[i].nodeId, nodeId)) continue;

        // millis() wraps every ~49 days; unsigned subtraction is correct
        // across the wrap, which is why age is computed rather than compared.
        const uint32_t age = now - _e[i].rxMillis;

        SensorReading& r = out[n];
        r = SensorReading();
        copyClamped(r.metric, sizeof(r.metric), _e[i].metric);
        copyClamped(r.unit,   sizeof(r.unit),   _e[i].unit);
        r.value     = _e[i].value;
        // Carried through, and it survives: SensorManager stamps only a
        // reading whose timestamp is zero. (It used to be overwritten
        // unconditionally, which is what the old note here said.)
        //
        // This is a mailbox, not a queue, so a slot that is not refilled is
        // re-emitted on every drain with the timestamp it first arrived with.
        // That is deliberate — a node reporting every five minutes should not
        // vanish from the latest-value table between reports — and it is why
        // ProcessingTask's backfill test matters here: once the value is more
        // than two minutes old, its repeats stop being treated as live.
        r.timestamp = _e[i].ts;
        const uint32_t lim = staleLimitMs(staleAfterMs, _e[i].gapMs[0], _e[i].gapMs[1]);
        r.quality   = (lim > 0 && age > lim)
                    ? QUALITY_ERROR
                    : QUALITY_GOOD;
        n++;
    }
    taskEXIT_CRITICAL(&_mux);
    return n;
}

int RemoteIngest::drainHistory(const char* nodeId, SensorReading* out, int maxOut) {
    if (nodeId == nullptr || out == nullptr || maxOut <= 0) return 0;
    int n = 0;
    taskENTER_CRITICAL(&_mux);

    // ── Queued history, oldest first, in whatever room is left ──────────────
    //
    // AFTER the latest values, deliberately. History drains a few readings per
    // tick; ahead of the current value it would leave the live dashboard
    // showing nothing for minutes while an outage's backlog cleared. Behind
    // it, nobody notices.
    //
    // Entries for other nodes are stepped over and kept: each node's plugin
    // drains its own, and a burst from one must not be discarded because
    // another's tick reached the queue first.
    int scanned = 0;
    while (n < maxOut && scanned < _hCount) {
        const int idx = (_hHead + scanned) % MAX_HISTORY;
        const Entry& e = _e[_h[idx].entry];
        if (!eq(e.nodeId, nodeId)) { scanned++; continue; }

        SensorReading& r = out[n];
        r = SensorReading();
        copyClamped(r.metric, sizeof(r.metric), e.metric);
        copyClamped(r.unit,   sizeof(r.unit),   e.unit);
        r.value     = _h[idx].value;
        r.timestamp = _h[idx].ts;      // authoritative; not stamped over
        r.quality   = QUALITY_GOOD;
        n++;

        // Remove it by shifting the entries in front of it back one place.
        // A linear move of at most MAX_HISTORY small structs, and it keeps the
        // queue a simple ring rather than one with holes in it.
        for (int k = scanned; k > 0; k--) {
            const int dst = (_hHead + k) % MAX_HISTORY;
            const int src = (_hHead + k - 1) % MAX_HISTORY;
            _h[dst] = _h[src];
        }
        _hHead = (_hHead + 1) % MAX_HISTORY;
        _hCount--;
    }
    taskEXIT_CRITICAL(&_mux);

    return n;
}

uint32_t RemoteIngest::ageMsForNode(const char* nodeId) const {
    if (nodeId == nullptr) return UINT32_MAX;

    const uint32_t now = millis();
    uint32_t best = UINT32_MAX;

    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (!_e[i].live || !eq(_e[i].nodeId, nodeId)) continue;
        const uint32_t age = now - _e[i].seenMs;
        if (age < best) best = age;
    }
    taskEXIT_CRITICAL(&_mux);

    return best;
}

void RemoteIngest::touch(const char* nodeId) {
    if (nodeId == nullptr) return;
    const uint32_t now = millis();
    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (_e[i].live && eq(_e[i].nodeId, nodeId)) _e[i].seenMs = now;
    taskEXIT_CRITICAL(&_mux);
}

// Deduplicating the node list is an O(n²) walk of string compares. Doing
// that under taskENTER_CRITICAL would hold interrupts off for far longer
// than put()/drain() do, so the lock is used only to take a linear snapshot
// and the dedup runs on the copy.
int RemoteIngest::_snapshotNodes(char (&out)[MAX_ENTRIES][MAX_NODE_ID]) const {
    int raw = 0;
    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (!_e[i].live) continue;
        memcpy(out[raw++], _e[i].nodeId, MAX_NODE_ID);
    }
    taskEXIT_CRITICAL(&_mux);

    // Compact in place, keeping first-seen order.
    int n = 0;
    for (int i = 0; i < raw; i++) {
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (eq(out[j], out[i])) { dup = true; break; }
        }
        if (!dup && n != i) memcpy(out[n], out[i], MAX_NODE_ID);
        if (!dup) n++;
    }
    return n;
}

int RemoteIngest::nodeCount() const {
    char ids[MAX_ENTRIES][MAX_NODE_ID];
    return _snapshotNodes(ids);
}

bool RemoteIngest::nodeIdAt(int index, char* out, size_t outLen) const {
    if (index < 0 || out == nullptr || outLen == 0) return false;

    char ids[MAX_ENTRIES][MAX_NODE_ID];
    const int n = _snapshotNodes(ids);
    if (index >= n) return false;

    copyClamped(out, outLen, ids[index]);
    return true;
}

int RemoteIngest::peekLatest(const char* nodeId, SensorReading* out, int maxOut,
                             uint32_t staleAfterMs) const {
    if (!nodeId || !out || maxOut <= 0) return 0;

    const uint32_t now = millis();

    int n = 0;
    taskENTER_CRITICAL(&_mux);
    for (int i = 0; i < MAX_ENTRIES && n < maxOut; i++) {
        if (!_e[i].live || !eq(_e[i].nodeId, nodeId)) continue;

        // One entry per (node, metric) is the mailbox's own invariant, so this
        // cannot normally fire — it is here because put() clamps long metric
        // names and two different names can clamp to the same sixteen bytes.
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (eq(out[j].metric, _e[i].metric)) { dup = true; break; }
        }
        if (dup) continue;

        // Unsigned difference, so it stays correct across the millis() wrap at
        // ~49 days.
        const uint32_t age = now - _e[i].rxMillis;

        out[n] = SensorReading();
        copyClamped(out[n].sensorId, sizeof(out[n].sensorId), _e[i].nodeId);
        copyClamped(out[n].metric,   sizeof(out[n].metric),   _e[i].metric);
        copyClamped(out[n].unit,     sizeof(out[n].unit),     _e[i].unit);
        out[n].value     = _e[i].value;
        out[n].timestamp = _e[i].ts;
        // The same rule drain() applies, and for the same reason: this is a
        // mailbox, so a slot that is never refilled keeps answering with the
        // value it first received. Reporting that as good would make a node
        // that died an hour ago indistinguishable from one reporting now.
        const uint32_t lim = staleLimitMs(staleAfterMs, _e[i].gapMs[0], _e[i].gapMs[1]);
        out[n].quality   = (lim > 0 && age > lim)
                         ? QUALITY_ERROR
                         : QUALITY_GOOD;
        n++;
    }
    taskEXIT_CRITICAL(&_mux);
    return n;
}

#endif  // FEATURE_REMOTE_NODES
