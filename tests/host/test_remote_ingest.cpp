// Host unit tests for src/sensors/RemoteIngest.{h,cpp}
//
// The mailbox now holds two different things and the difference is the point:
//
//   put()            one slot per (node, metric), overwritten. The live value.
//   putHistorical()  a queue. Readings a node buffered through an outage, each
//                    a distinct measurement with its own timestamp.
//
// Feeding the second kind through the first is what this file exists to stop
// happening again: fifteen buffered temperatures went into one slot and
// fourteen of them were overwritten microseconds after arriving, so a node's
// entire outage buffer delivered exactly one reading.
//
// The ordering in drain() is the subtle part and is tested hardest. Latest
// values come first and history fills what is left, because history drains a
// few readings per tick — ahead of the current value it would leave the live
// dashboard blank for minutes while a backlog cleared.
#include <stdint.h>
#include <string.h>
#include <stdio.h>

// The implementation is guarded by this, and the CI harness compiles every
// host test with the same bare command line — no -D flags. Defined here so the
// test carries its own configuration rather than depending on how it is
// invoked, which is the same reason test_refresh_cadence.cpp sets its knobs
// before the include.
#define FEATURE_REMOTE_NODES 1

#include "src/sensors/RemoteIngest.cpp"
#include "check.h"

static const uint32_t T0 = 1750000000u;   // a real epoch

static RemoteIngest& fresh() {
    static RemoteIngest r;
    r = RemoteIngest();
    hostSetMillis(100000);
    return r;
}

// ---------------------------------------------------------------------------
// The live slot still behaves like a mailbox
// ---------------------------------------------------------------------------
static void test_put_overwrites() {
    RemoteIngest& ri = fresh();
    CHECK(ri.put("out", "temperature", 20.0f, "C", T0));
    CHECK(ri.put("out", "temperature", 21.0f, "C", T0 + 60));

    SensorReading out[8];
    const int n = ri.drain("out", out, 8, 0);
    CHECK_EQ(n, 1);                       // one slot, not two
    CHECK(out[0].value > 20.99f && out[0].value < 21.01f);
}

// ---------------------------------------------------------------------------
// History is a queue, and that is the whole difference
// ---------------------------------------------------------------------------
static void test_history_keeps_every_reading() {
    RemoteIngest& ri = fresh();
    for (int i = 0; i < 5; i++)
        CHECK(ri.putHistorical("out", "temperature", 10.0f + i, "C", T0 + i * 60));
    CHECK_EQ(ri.historyPending(), 5);

    SensorReading out[8];
    const int n = ri.drain("out", out, 8, 0);
    CHECK_EQ(n, 5);
    CHECK_EQ(ri.historyPending(), 0);

    // Oldest first, each with its own timestamp — the record is only useful in
    // order and only truthful with the times the node actually measured at.
    for (int i = 0; i < 5; i++) {
        CHECK(out[i].value > 9.99f + i && out[i].value < 10.01f + i);
        CHECK_EQ((long long)out[i].timestamp, (long long)(T0 + i * 60));
    }
}

// The ordering that keeps the live dashboard current while a backlog drains.
static void test_latest_comes_before_history() {
    RemoteIngest& ri = fresh();
    for (int i = 0; i < 6; i++)
        ri.putHistorical("out", "temperature", 10.0f + i, "C", T0 + i * 60);
    ri.put("out", "temperature", 30.0f, "C", T0 + 600);
    ri.put("out", "humidity",    55.0f, "%", T0 + 600);

    SensorReading out[4];
    const int n = ri.drain("out", out, 4, 0);
    CHECK_EQ(n, 4);

    // The two live values first...
    CHECK(out[0].value > 29.99f && out[0].value < 30.01f);
    CHECK_STREQ(out[1].metric, "humidity");
    // ...then history, oldest first, in the two slots that were left.
    CHECK(out[2].value > 9.99f  && out[2].value < 10.01f);
    CHECK(out[3].value > 10.99f && out[3].value < 11.01f);

    // And the rest is still queued rather than dropped.
    CHECK_EQ(ri.historyPending(), 4);
}

// A backlog wider than one tick has to survive being drained in pieces, in
// order, with nothing repeated and nothing skipped.
static void test_history_drains_across_ticks() {
    RemoteIngest& ri = fresh();
    const int TOTAL = 20;
    for (int i = 0; i < TOTAL; i++)
        ri.putHistorical("out", "temperature", (float)i, "C", T0 + i * 60);

    int seen = 0;
    for (int tick = 0; tick < 10 && seen < TOTAL; tick++) {
        SensorReading out[3];
        const int n = ri.drain("out", out, 3, 0);
        for (int i = 0; i < n; i++) {
            CHECK(out[i].value > (float)seen - 0.01f);
            CHECK(out[i].value < (float)seen + 0.01f);
            CHECK_EQ((long long)out[i].timestamp, (long long)(T0 + seen * 60));
            seen++;
        }
    }
    CHECK_EQ(seen, TOTAL);
    CHECK_EQ(ri.historyPending(), 0);
}

// Two nodes recovering at once must not eat each other's backlog: each
// plugin drains its own node, and the queue is shared.
static void test_history_is_per_node() {
    RemoteIngest& ri = fresh();
    ri.putHistorical("a", "temperature", 1.0f, "C", T0);
    ri.putHistorical("b", "temperature", 2.0f, "C", T0 + 1);
    ri.putHistorical("a", "temperature", 3.0f, "C", T0 + 2);
    ri.putHistorical("b", "temperature", 4.0f, "C", T0 + 3);

    SensorReading out[8];
    int n = ri.drain("a", out, 8, 0);
    CHECK_EQ(n, 2);
    CHECK(out[0].value > 0.99f && out[0].value < 1.01f);
    CHECK(out[1].value > 2.99f && out[1].value < 3.01f);

    // b's entries were stepped over, not consumed.
    CHECK_EQ(ri.historyPending(), 2);
    n = ri.drain("b", out, 8, 0);
    CHECK_EQ(n, 2);
    CHECK(out[0].value > 1.99f && out[0].value < 2.01f);
    CHECK(out[1].value > 3.99f && out[1].value < 4.01f);
    CHECK_EQ(ri.historyPending(), 0);
}

// ---------------------------------------------------------------------------
// Refusals
// ---------------------------------------------------------------------------

// A backdated reading whose date is wrong is worse than a gap: it gets filed
// under an hour it did not happen in and corrupts the record it was meant to
// complete. A node with no clock sends 0, and 0 must not become 1970.
static void test_history_refuses_a_reading_with_no_clock() {
    RemoteIngest& ri = fresh();
    CHECK(!ri.putHistorical("out", "temperature", 20.0f, "C", 0));
    CHECK(!ri.putHistorical("out", "temperature", 20.0f, "C", 12345));
    CHECK_EQ(ri.historyPending(), 0);

    // The live path still accepts one, because there the collector stamps on
    // arrival and the value is current by definition.
    CHECK(ri.put("out", "temperature", 20.0f, "C", 0));
}

static void test_history_refuses_nonsense() {
    RemoteIngest& ri = fresh();
    CHECK(!ri.putHistorical(nullptr, "temperature", 1.0f, "C", T0));
    CHECK(!ri.putHistorical("out", nullptr, 1.0f, "C", T0));
    CHECK(!ri.putHistorical("out", "", 1.0f, "C", T0));
    CHECK(!ri.putHistorical("out", "temperature", NAN, "C", T0));
    CHECK(!ri.putHistorical("out", "temperature", INFINITY, "C", T0));
    CHECK_EQ(ri.historyPending(), 0);
}

// Full queue sheds the OLDEST, and says so by returning false — the same rule
// the node applies to its own buffer, for the same reason: the recent readings
// are the ones that say what is happening now.
static void test_full_queue_drops_the_oldest() {
    RemoteIngest& ri = fresh();
    const int CAP = 64;                    // REMOTE_HISTORY_SLOTS
    for (int i = 0; i < CAP; i++)
        CHECK(ri.putHistorical("out", "temperature", (float)i, "C", T0 + i));
    CHECK_EQ(ri.historyPending(), CAP);

    // One too many: accepted, but it cost the oldest and the caller is told.
    CHECK(!ri.putHistorical("out", "temperature", 999.0f, "C", T0 + CAP));
    CHECK_EQ(ri.historyPending(), CAP);

    SensorReading out[1];
    CHECK_EQ(ri.drain("out", out, 1, 0), 1);
    CHECK(out[0].value > 0.99f && out[0].value < 1.01f);   // 0 was shed, not 1
}

// The queue must survive being wrapped around its ring many times over.
static void test_ring_wraps_cleanly() {
    RemoteIngest& ri = fresh();
    int expect = 0, produced = 0;
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < 5; i++) {
            // Sequenced deliberately: `produced` was read twice in one call
            // here, which is undefined behaviour and which -Wsequence-point
            // caught. A test that is itself undefined proves nothing.
            const int v = produced++;
            ri.putHistorical("out", "temperature", (float)v, "C",
                             T0 + (uint32_t)v);
        }
        SensorReading out[5];
        const int n = ri.drain("out", out, 5, 0);
        CHECK_EQ(n, 5);
        for (int i = 0; i < n; i++) {
            CHECK(out[i].value > (float)expect - 0.01f);
            CHECK(out[i].value < (float)expect + 0.01f);
            expect++;
        }
    }
    CHECK_EQ(ri.historyPending(), 0);
    CHECK_EQ(expect, produced);
}

// ---------------------------------------------------------------------------
// The live path's own guarantees, unchanged
// ---------------------------------------------------------------------------
static void test_staleness_still_marks_the_live_value() {
    RemoteIngest& ri = fresh();
    ri.put("out", "temperature", 20.0f, "C", T0);
    hostAdvanceMillis(700000);             // 11.7 minutes

    SensorReading out[4];
    CHECK_EQ(ri.drain("out", out, 4, 600000), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_ERROR);
}

// A metric that arrives less often than the node posts (a sensor with its own,
// longer interval_s) is judged by its own gap, not the node-wide limit — by
// the shorter of the last two, so one outage does not stretch the limit for
// the next.
static void test_staleness_follows_a_metrics_own_gap() {
    RemoteIngest& ri = fresh();
    const uint32_t tenMin = 600000;
    ri.put("air", "pm25", 5.0f, "ug/m3", T0);
    hostAdvanceMillis(30 * 60000);
    ri.put("air", "pm25", 6.0f, "ug/m3", T0 + 1800);
    hostAdvanceMillis(30 * 60000);
    ri.put("air", "pm25", 7.0f, "ug/m3", T0 + 3600);   // two 30-minute gaps

    SensorReading out[2];
    hostAdvanceMillis(40 * 60000);                      // 40 min: within 75
    CHECK_EQ(ri.drainLatest("air", out, 2, tenMin), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_GOOD);
    CHECK_EQ(ri.peekLatest("air", out, 2, tenMin), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_GOOD);
    hostAdvanceMillis(36 * 60000);                      // 76 min: past 2.5 gaps
    CHECK_EQ(ri.drainLatest("air", out, 2, tenMin), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_ERROR);

    CHECK_EQ(RemoteIngest::staleLimitMs(tenMin, 0, 0), tenMin);       // nothing seen
    CHECK_EQ(RemoteIngest::staleLimitMs(tenMin, 60000, 0), tenMin);   // a short gap
    CHECK_EQ(RemoteIngest::staleLimitMs(tenMin, 1800000, 0), 4500000u);   // one gap seen
    CHECK_EQ(RemoteIngest::staleLimitMs(tenMin, 60000, 60000), tenMin);
    CHECK_EQ(RemoteIngest::staleLimitMs(tenMin, 1800000, 7200000), 4500000u);
    CHECK_EQ(RemoteIngest::staleLimitMs(0, 1800000, 1800000), 0u);   // disabled stays so
}

// History is never marked stale by the same rule. It is old BY DEFINITION —
// that is what makes it history — and flagging it as an error would throw away
// exactly the readings the queue exists to deliver.
static void test_history_is_not_stale_merely_for_being_old() {
    RemoteIngest& ri = fresh();
    ri.putHistorical("out", "temperature", 20.0f, "C", T0);
    hostAdvanceMillis(700000);

    SensorReading out[4];
    CHECK_EQ(ri.drain("out", out, 4, 600000), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_GOOD);
}

// An empty POST ("readings": [], docs/NODE_CONFIG.md §3) says the node is
// alive and nothing more. It must move last-seen — or a node whose sensors all
// failed would drop off the status list while it is still talking — and it
// must NOT make the values it last sent look fresh: those are as old as they
// were, and drain() has to keep calling them stale.
static void test_touch_moves_last_seen_not_the_values() {
    RemoteIngest& ri = fresh();
    ri.put("out", "temperature", 20.0f, "C", T0);
    hostAdvanceMillis(700000);
    CHECK(ri.ageMsForNode("out") >= 700000u);

    ri.touch("out");
    CHECK(ri.ageMsForNode("out") < 1000u);

    SensorReading out[4];
    CHECK_EQ(ri.drain("out", out, 4, 600000), 1);
    CHECK_EQ((int)out[0].quality, (int)QUALITY_ERROR);

    // A node the mailbox has never held is not invented by a touch.
    ri.touch("ghost");
    CHECK_EQ(ri.ageMsForNode("ghost"), UINT32_MAX);
    CHECK_EQ(ri.nodeCount(), 1);
    ri.touch(nullptr);                     // and nullptr is harmless
}

// ---------------------------------------------------------------------------
// historyRoom() — the number a sender is told to wait on
// ---------------------------------------------------------------------------
//
// /api/ingest reads this to decide where to stop taking a batch, so what it
// says has to be true at the boundary and not merely near it. Two ways of
// being subtly wrong would both be invisible until an outage: one off at the
// top means a batch always sheds its last reading, and a negative number means
// "room" reads as plenty to any caller that only tested `> 0` — or as an
// enormous number to one that stored it unsigned.
static void test_history_room_counts_down_to_zero_and_stops() {
    RemoteIngest& ri = fresh();
    const int CAP = 64;                    // REMOTE_HISTORY_SLOTS
    CHECK_EQ(ri.historyRoom(), CAP);

    for (int i = 0; i < CAP; i++) {
        CHECK_EQ(ri.historyRoom(), CAP - i);
        CHECK(ri.putHistorical("out", "temperature", (float)i, "C", T0 + i));
    }
    CHECK_EQ(ri.historyRoom(), 0);
    CHECK_EQ(ri.historyPending(), CAP);

    // Past full it stays zero rather than going negative — putHistorical()
    // sheds to make room, so the count never grows past the cap either.
    CHECK(!ri.putHistorical("out", "temperature", 999.0f, "C", T0 + CAP));
    CHECK_EQ(ri.historyRoom(), 0);

    // And it comes back as the queue drains, which is the whole point: a node
    // told to wait has to be able to find out when to stop waiting.
    SensorReading out[8];
    CHECK_EQ(ri.drain("out", out, 8, 0), 8);
    CHECK_EQ(ri.historyRoom(), 8);
}

// A reading that made the queue shed its oldest is still IN the queue. The
// false it returns says what it cost, not that it failed — and reading it as
// a failure is a duplicate-data bug at the ingest endpoint, which would then
// tell the node it took nothing and receive a second copy of the same batch.
static void test_a_shed_is_not_a_refusal() {
    RemoteIngest& ri = fresh();
    const int CAP = 64;
    for (int i = 0; i < CAP; i++)
        CHECK(ri.putHistorical("out", "temperature", (float)i, "C", T0 + i));

    CHECK(!ri.putHistorical("out", "temperature", 999.0f, "C", T0 + CAP));

    // Drain the lot: the newcomer is there, at the end, and reading 0 is not.
    SensorReading out[CAP];
    CHECK_EQ(ri.drain("out", out, CAP, 0), CAP);
    CHECK(out[0].value > 0.99f && out[0].value < 1.01f);              // 0 shed
    CHECK(out[CAP - 1].value > 998.9f && out[CAP - 1].value < 999.1f);
    CHECK_EQ(ri.historyPending(), 0);
}

// ---------------------------------------------------------------------------
// A queued reading names its (node, metric) by the pair's slot. A slot that
// only history has claimed holds no latest value: it is not drained, peeked
// or counted as a node until the node's next put().
// ---------------------------------------------------------------------------
static void test_history_only_pair_is_not_a_latest_value() {
    RemoteIngest& ri = fresh();
    CHECK(ri.putHistorical("late", "humidity", 55.0f, "%", T0));
    CHECK_EQ(ri.nodeCount(), 0);
    CHECK_EQ(ri.ageMsForNode("late"), UINT32_MAX);
    SensorReading out[8];
    CHECK_EQ(ri.peekLatest("late", out, 8), 0);
    CHECK_EQ(ri.drainLatest("late", out, 8, 0), 0);
    CHECK_EQ(ri.drainHistory("late", out, 8), 1);
    CHECK(strcmp(out[0].metric, "humidity") == 0);
    CHECK(strcmp(out[0].unit, "%") == 0);
    CHECK_EQ(out[0].timestamp, T0);

    CHECK(ri.put("late", "humidity", 56.0f, "%", 0));
    CHECK_EQ(ri.nodeCount(), 1);
    CHECK_EQ(ri.drainLatest("late", out, 8, 0), 1);
}

static void test_history_with_no_free_slot_is_refused() {
    RemoteIngest& ri = fresh();
    char metric[8];
    for (int i = 0; i < RemoteIngest::MAX_ENTRIES; i++) {
        snprintf(metric, sizeof(metric), "m%d", i);
        CHECK(ri.put("full", metric, 1.0f, "", 0));
    }
    CHECK(!ri.putHistorical("other", "temperature", 1.0f, "C", T0));
    CHECK_EQ(ri.historyPending(), 0);
    CHECK(ri.putHistorical("full", "m3", 2.0f, "", T0));   // a pair it has
    SensorReading out[4];
    CHECK_EQ(ri.drainHistory("full", out, 4), 1);
    CHECK(strcmp(out[0].metric, "m3") == 0);
}

static void test_long_names_keep_one_slot() {
    RemoteIngest& ri = fresh();
    // Longer than the fields: stored cut short, and found again as stored.
    const char* node   = "a_node_name_longer_than_sixteen";
    const char* metric = "pm2_5_atmospheric_x";
    for (int i = 0; i < 60; i++)
        CHECK(ri.putHistoricalEx(node, metric, (float)i, "ug", T0 + i) != RemoteIngest::HistPut::Refused);
    CHECK(ri.put("other", "temp", 1.0f, "C", 0));       // the table is not full
    for (int i = 0; i < 5; i++) CHECK(ri.put(node, metric, (float)i, "ug", 0));
    CHECK_EQ(ri.nodeCount(), 2);
}

static void test_put_historical_ex_says_what_happened() {
    RemoteIngest& ri = fresh();
    CHECK(ri.putHistoricalEx("out", "t", 1.0f, "C", 0) == RemoteIngest::HistPut::Refused);   // no clock
    CHECK(ri.putHistoricalEx("out", "t", 1.0f, "C", T0) == RemoteIngest::HistPut::Queued);
    for (int i = 1; i < 64; i++) ri.putHistorical("out", "t", (float)i, "C", T0 + i);
    CHECK(ri.putHistoricalEx("out", "t", 99.0f, "C", T0 + 99) == RemoteIngest::HistPut::Shed);
}

static void test_a_node_nobody_listens_for_cannot_fill_the_queue() {
    RemoteIngest& ri = fresh();
    ri.listen("good");
    CHECK(ri.isHeard("good"));
    CHECK(!ri.isHeard("orphan"));
    CHECK_EQ(ri.historyRoomFor("orphan"), 0);
    const int share = ri.historyRoomFor("good");
    CHECK(share > 0);
    CHECK(share < ri.historyRoom());                     // one node never takes it all
    for (int i = 0; i < share; i++)
        CHECK(ri.putHistorical("good", "temperature", (float)i, "C", 1766500000u + i));
    CHECK_EQ(ri.historyRoomFor("good"), 0);
    ri.listen("other");
    CHECK(ri.historyRoomFor("other") > 0);
    ri.unlisten("good");
    CHECK(!ri.isHeard("good"));
}

static void test_a_renamed_node_keeps_what_was_queued() {
    RemoteIngest& ri = fresh();
    CHECK(ri.putHistorical("old", "temperature", 1.0f, "C", 1766500000u));
    ri.renameNode("old", "new");
    SensorReading out[4];
    CHECK_EQ(ri.drainHistory("old", out, 4), 0);
    CHECK_EQ(ri.drainHistory("new", out, 4), 1);
}

int main() {
    RUN(test_put_overwrites);
    RUN(test_history_keeps_every_reading);
    RUN(test_latest_comes_before_history);
    RUN(test_history_drains_across_ticks);
    RUN(test_history_is_per_node);
    RUN(test_history_refuses_a_reading_with_no_clock);
    RUN(test_history_refuses_nonsense);
    RUN(test_full_queue_drops_the_oldest);
    RUN(test_ring_wraps_cleanly);
    RUN(test_staleness_still_marks_the_live_value);
    RUN(test_staleness_follows_a_metrics_own_gap);
    RUN(test_history_is_not_stale_merely_for_being_old);
    RUN(test_touch_moves_last_seen_not_the_values);
    RUN(test_history_room_counts_down_to_zero_and_stops);
    RUN(test_a_shed_is_not_a_refusal);
    RUN(test_history_only_pair_is_not_a_latest_value);
    RUN(test_history_with_no_free_slot_is_refused);
    RUN(test_long_names_keep_one_slot);
    RUN(test_put_historical_ex_says_what_happened);
    RUN(test_a_node_nobody_listens_for_cannot_fill_the_queue);
    RUN(test_a_renamed_node_keeps_what_was_queued);
    return SUMMARY();
}
