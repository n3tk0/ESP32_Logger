# The battery node, over ESP-NOW

A second kind of sensor node: a XIAO ESP32-C3 with a BME280 and a 21700 cell,
deep sleeping between measurements and reporting over ESP-NOW instead of WiFi.

The existing ESP8266 node in [`../node/`](../node/README.md) is untouched by any
of this. It stays awake, posts JSON to `POST /api/ingest`, and is not a battery
design. This is the battery design, and it is a separate device, a separate
firmware and a separate ingest path.

**Status.** Both ends are implemented. The collector is behind
`FEATURE_ESPNOW_INGEST`: the wire format (`src/espnow/EspNowProto.h`), the
signature (`src/espnow/EspNowAuth.h`), the battery model
(`src/power/BatteryModel.h`), the node bookkeeping (`src/espnow/NodeTable.h`)
and the radio (`src/espnow/EspNowIngest.cpp`). The node firmware is
[`node_espnow/`](../node_espnow/README.md), a separate PlatformIO project that
compiles three of those headers so the two cannot drift apart. The dashboard
warning badge is not written yet.

Since the node configuration contract ([`NODE_CONFIG.md`](NODE_CONFIG.md)) the
node is no longer a BME280 compiled in: it runs the shared config document
(sensor list, interval, pins, divider, radio tuning, sleep), reports readings
as `DATA2` frames, pulls a changed config from the collector in the wake after
the change, and has a setup page of its own. §9 below is what that costs and
why it is shaped the way it is.

Nothing has been run on hardware. Everything below that describes behaviour on
a board is a design statement, not an observation, and the two places most
likely to need revising once one exists are marked where they appear.

---

## 1. Why the node has to heal itself

The failure this design has to survive is the router moving to another channel.
It happens on its own — most consumer access points re-pick a channel on reboot,
after a firmware update, or when their automatic channel selection decides the
band got noisy.

When it happens, the collector follows: it is a station, it reconnects, and it
lands on the new channel. The node does not follow, because it was asleep. It
wakes, transmits on the old channel, and nobody hears it.

The obvious fix is to have the collector notice the silence and do something
about it. **It cannot, and the reason is worth writing down so it does not get
re-proposed.** To reach a node sitting on channel 6, the collector has to be on
channel 6 — and it cannot be, because it is a station associated to an access
point on channel 11 and moving off that channel drops the link. It could hop
briefly, but the node is awake for roughly a third of a second per minute and at
an unknown offset, so "briefly" means holding the wrong channel for a full wake
interval. That is a minute with no WiFi, no web interface and no exporters,
repeated until the node happens to be listening.

So the collector cannot heal the link. What it *can* do is notice, and that is
worth having on its own account:

* it knows each node's expected interval from provisioning, so silence past
  three intervals means something is wrong;
* it can say so — a node marked offline on the web interface and on the Kindle
  dashboard, rather than a stale reading that looks current.

That is the collector's half of the job. The healing is the node's.

## 2. The node's half: an acknowledgement it stays awake for

After transmitting, the node holds the radio in receive for a short window and
waits for an `AckMsg` from the collector.

```
wake → read sensors → send DATA → listen (≤ 30 ms, exits early on arrival) → sleep
```

Three things ride on that reply, and each pays for the window on its own:

**Time.** The XIAO ESP32-C3 has no 32 kHz crystal fitted, so deep sleep is timed
by the internal RC oscillator, which drifts by percent, not by parts per
million. The node has no NTP either — it never associates to the access point.
The `epoch` in the ACK is its only source of wall-clock time, and it needs one
to timestamp readings it had to buffer.

That synchronisation happens on **every** ACK, and deliberately so — the
alternative, syncing on a schedule, would save the node nothing. The 14 bytes
are already in flight, the node is already holding its radio open waiting for
them, and `settimeofday()` writes RTC memory rather than flash. The cost of
correcting the clock every wake is zero; the cost of correcting it every hour
instead is up to an hour of accumulated RC drift on the timestamps in between.

**How far it has actually drifted** is measured on the collector, not reported
by the node. Every `DataMsg` already carries the node's own `epoch`, so the
difference against the collector's clock is free — no extra byte on the air, no
extra wake, and no flash write on a device that spends its life asleep. It
shows on the Battery nodes page as the `clock:` badge (negative means the node
is behind), and crossing `ESPNOW_SKEW_WARN_S` — 60 seconds by default — writes
one line to `/error_log.txt`, at most once an hour per node, so a drifting node
is visible on a device nobody has a serial cable attached to.

A healthy node reads a few seconds at most. A large figure does not mean the
oscillator is bad; it means the ACKs are not arriving, and the drift is simply
what that looks like from the outside.

**Configuration.** `intervalS` lets the wake period be changed from the
collector's web interface, without walking to a node that may be behind a wall
or on a roof. The whole config document rides on the same ACK now: a flag bit,
`EN_ACK_CFG_PENDING`, says the collector holds a newer one, and the node pulls
it before it goes back to sleep (§9).

**Liveness.** This is the part that heals the channel. The radio's own send
callback reports whether the frame was acknowledged at the MAC layer, which
catches a wrong channel; the application-level ACK catches strictly more, and
its absence is what the node acts on.

A correction to an earlier version of this document, because it matters for
what the node has to do on its own. A collector that was reflashed and lost its
peer table **cannot tell the node so.** ESP-NOW decrypts an incoming frame only
from a peer it already holds the key for, so the node's reports are dropped by
the radio before any code on the collector runs. `EN_ACK_REDISCOVER` exists and
is correct, but it is reachable only in the narrow case where the peer entry
survived and the node record did not. Such an ACK does not count as a
delivery: the node keeps its backlog, and pairs again under the same
`link.rescan_min_s` limit as the rescan rather than on every wake.

Recovery from a reflashed collector is therefore the node's, by the same route
as everything else: enough unanswered wakes, and it runs the pairing sweep
again.

### What the window costs

Receive on an ESP32-C3 draws around 85 mA. A fixed 30 ms window at one wake per
minute would be 1.0 mAh/day against a budget of about 9.7 — a tenth of the
battery for something that normally completes in single-digit milliseconds.

So the window is a **ceiling, not a duration**: the node leaves receive the
moment the frame arrives. The collector replies straight from its receive
callback with no filesystem or network work in between, so the usual turnaround
is a few milliseconds and the average cost lands near 0.3 mAh/day. The 30 ms
only gets spent on the wakes where the reply never comes — which are exactly the
wakes that are about to trigger a rescan anyway.

### And the rescan itself

Three consecutive wakes with no reply (`link.rescan_fails`), and the node does a
passive scan for its access point, takes the channel it finds, stores it, and
carries on. If the access point is gone and the network the collector
announced it is moving to (`link.next_ssid`, NODE_CONFIG.md §4) is on the air,
the node asks for the collector there with one signed DISCOVER and, only if
it answers, switches to that network and keeps the old name as the fallback. If
nothing moved and nobody answers, it runs the signed pairing sweep: a
collector that was reflashed, or moved to a network the node was never told
about, answers a DISCOVER from a node already in its table.

Two bounds on that, in opposite directions:

* **At most once an hour** (`link.rescan_min_s`, 300 s to 7 days). A collector that is simply
  switched off would otherwise make the node scan every single minute, and a
  scan is 1.5–2 s of radio — an order of magnitude more than a normal wake.
  The ceiling turns a dead collector from a battery emergency into a rounding
  error. With the sweep now also running when the access point is where it
  always was, a switched-off collector costs a scan *and* a sweep an hour —
  about 3.5 s of radio, ~2 mAh/day while it stays off, against ~1 before. That
  is the price of a reflashed or moved collector being found at all; before,
  a node whose access point stayed on the air never swept, and the recovery
  this section promised for a reflashed collector did not happen.
* **Immediately on the first eligible failure.** The ceiling is a rate limit,
  not a schedule. A channel move at 14:03 is recovered at the next wake, not at
  15:00. Losing an hour of readings to a router reboot would be the wrong trade.

The ceiling is counted in **wakes**, not in seconds off the clock, and that is
not an implementation detail. The clock is the one quantity on this node that
jumps: `settimeofday()` moves it from a few hundred to 1.75 billion the first
time a collector answers, and a limit measured against it is either bypassed
entirely or stuck for weeks depending on which side of that jump its two
readings fell. A count of wakes cannot be wrong about elapsed time.

The node stores **both the BSSID and the SSID** of the access point. The BSSID
is exact; the SSID is the fallback, because a mesh or a repeater changes the
BSSID under you while the SSID stays put.

## 3. Provisioning

The shared key (LMK, 16 bytes) is set on both sides at build time — or, on the
node, typed on its setup page (§9), which never sends it anywhere — which is
what removes the chicken-and-egg problem of exchanging a key over a link that
needs the key:

```
-DFEATURE_ESPNOW_INGEST -DESPNOW_LMK='"16-byte-secret!!"'
```

**One key for every node, not one per node.** A per-node key would be better —
one compromised node would then not be every node — but it needs somewhere to
store eight of them and a UI to enter them, and this feature has neither yet.
For one to three nodes on a home network that is the right trade; it is written
here so it is a decision rather than an oversight.

```
Node with no stored channel:
    for ch in 1..13:  broadcast DISCOVER{mac, nodeId, nonce, HMAC}, wait ~120 ms

Collector, only while a pairing window is open:
    verify the HMAC
    reply, BROADCAST and in the clear, signed, addressed by a target field:
        WELCOME{nodeId, channel, ssid, bssid, interval, epoch, target, tag}
    only then add the peer with its LMK — from here on everything is encrypted

Node: check the target is us, check the tag, store it in NVS, sleep.
```

**WELCOME is broadcast and signed, not unicast and encrypted, and that is
forced.** ESP-NOW decrypts an incoming frame only from a peer already added
with the key — so for the node to receive an encrypted WELCOME it would have to
have added the collector as a peer already, which means knowing the collector's
MAC address, which is what the WELCOME is for. No ordering resolves that.

So the reply goes out in the clear to the broadcast address, carries the MAC it
is meant for, and is authenticated exactly as DISCOVER is. A node ignores one
addressed to somebody else, and one whose tag does not verify — and the target
field is inside the signed region, so a valid WELCOME cannot be retargeted at a
different node by anyone in range.

What that discloses is an SSID and a BSSID, both of which the access point
broadcasts continuously anyway, plus a node number and a wake interval.

Both signatures are produced and checked by `src/espnow/EspNowAuth.h`, which
both firmwares compile. A signature is the kind of thing two implementations
get subtly different — the covered region, the truncation length — and the
failure mode is a node that pairs with nothing while each side looks correct on
its own.

`DISCOVER` is broadcast, and broadcast cannot be encrypted, so it is signed
instead — the first 8 bytes of HMAC-SHA256 over the frame. That proves the
sender holds the key, which is what stops a stranger's node from being adopted
by being carried past the house during a pairing window. It does not make the
frame private: it is readable in the clear and leaks a MAC address. The pairing
window being short and deliberately opened is the rest of the defence.

**How the window is opened today: by power-cycling the collector.** A collector
that has no nodes provisioned listens for two minutes after it comes up
(`ESPNOW_BOOT_PAIRING_S`), and that is the entire provisioning interface for
now. `espnowBeginPairing()` exists for a button in the web interface to call;
the button is not built. Once a node is paired the window never opens again on
its own, so a second node needs that button — or a collector with its node file
removed.

The node table is persisted to `/espnow_nodes.bin` on LittleFS: written whole
on a provisioning change and once a day, never per frame. The daily write is
what keeps the battery history across a reboot; without it every power cut
would cost five days of history before `battery_days` could be answered again.

## 4. The wire format

Defined once, in `src/espnow/EspNowProto.h`, and compiled by both sides — a
change there is a change to both or it does not build. Layout is asserted at
compile time and re-checked on the host by
[`tests/host/test_espnow_proto.cpp`](../tests/host/test_espnow_proto.cpp); the
decisions made about an arriving frame live in `src/espnow/NodeTable.h` and are
tested by [`tests/host/test_espnow_nodetable.cpp`](../tests/host/test_espnow_nodetable.cpp).

Two wraps are handled there that are easy to miss and fail exactly once, months
in, on a device nobody is watching: the sequence number wraps after 65,536
frames — about six weeks at one a minute — and `millis()` wraps after 49 days.
Comparing either numerically would silence a node or mark every node offline.

| message | direction | bytes | carries |
|---|---|---|---|
| `DataMsg`     | node → collector | 24 (1 sample) … 192 (15) | sequence, flags, node epoch, samples |
| `AckMsg`      | collector → node | 14 | echoed sequence, channel, epoch, interval |
| `DiscoverMsg` | node → broadcast | 22 | MAC, nonce, truncated HMAC |
| `WelcomeMsg`  | collector → broadcast | 65 | node id, channel, SSID, BSSID, interval, target, tag |
| `DATA2`       | node → collector | 12 + per sample 3 + 6 × values | what this node now sends: (metric id, index, float) per value |
| `CfgGetMsg`   | node → collector | 8 | "send me the config from offset N" |
| `CfgChunkMsg` | both ways (`CFG`, `CFG_REPORT`) | 11 + ≤ 200 | one slice of the config document |
| `CfgAckMsg`   | node → collector | 79 | applied, or rejected with field and reason |

It is binary rather than JSON because ESP-NOW carries at most 250 bytes per
frame and that is a MAC-layer limit, not a buffer. The JSON the ESP8266 node
posts measures 237 bytes for a BME280 plus battery — inside the cap with 13
bytes to spare, until an ingest token is added and it becomes 264 and does not
fit at all.

The saving is not the point. Fitting fifteen samples in one frame is the point:
that is what lets a node that could not reach the collector keep its readings in
RTC memory and send them as one burst when the link comes back, with `dt_s` on
each sample giving it an honest timestamp.

With `DATA2` a sample is as wide as the config makes it — 27 bytes for a
BME280 with battery, 83 for the widest (thirteen values) — so the node keeps
its backlog as a 1 KB pool of variable-length samples
(`node_espnow/src/Backlog.h`) rather than a fixed array: 35 BME280 readings,
or 12 of the widest. A frame carries the
oldest ones that fit (seven, for the BME280 node) beside the live reading,
which is always last; the ACK removes exactly those, and a longer backlog
drains over the next wakes. When the pool fills it drops the **oldest**,
because losing the start of an outage beats losing the end.

### What the collector does with that burst

The newest sample goes into `RemoteIngest`'s mailbox slot — the live value, the
one the dashboard reads. Everything the node buffered goes into a **separate
queue** (`putHistorical()`), because the mailbox holds one value per
(node, metric) and overwrites: fed through it, fourteen of fifteen readings
were lost microseconds after arriving, which is what this code did at first.

Three changes were needed to make an outage stop being a gap, and each is
somewhere different:

| | |
|---|---|
| `RemoteIngest` | a queue beside the mailbox, drained oldest-first |
| `SensorManager` | stamps a reading **only when its timestamp is zero**, so a plugin that knows when it measured keeps that time |
| `ProcessingTask` | routes a backfilled reading to storage and the trend grid, but **not** to the live ring or to alerts |

That last row is the one worth understanding. A backfilled reading is old by
construction. In the live ring it would draw a chart line jumping backwards and
read as the current measurement; fed to `AlertEngine`, which measures how long
a condition has held, an hour of history arriving in one burst would either
fire a duration rule instantly or clear one that is still true. An alert is a
statement about now. The trend grid buckets by the reading's own hour, so a
late arrival lands where it was measured — that is the chart where the gap
closes.

Latest values are drained **before** history, and that ordering is deliberate:
history comes a few readings per tick, so ahead of the current value it would
leave the dashboard showing nothing for minutes while a backlog cleared.

The queue holds 64 readings — one node's full `DATA` burst was fourteen
samples of four metrics, or fifty-six; a `DATA2` frame carries at most
fourteen samples' worth of values too, since the frame, not the node's pool,
is the unit that arrives at once. When it overflows it sheds the oldest
and counts it in `EspNowIngestStats::historyCollapsed`, because a backlog that
keeps overflowing is a tuning fact worth being able to see.

A backdated reading can also be dropped for a reason that has nothing to do
with the queue: neither the node nor the collector had a real clock when the
burst arrived, so there is no date to file it under. That is
`historyNoClock`, and it is counted apart from the overflow because the two
ask for opposite things — an overflowing queue wants a bigger queue, a burst
with no clock wants NTP or an RTC, and no amount of queue will help it. They
were one counter until a review pointed out that a single number covering both
sends people to tune the thing that was never wrong.

Every field that can be missing has a reserved value meaning "not measured",
mapped to NaN on the way out. A BMP280 has no humidity sensor, and reporting
that as `0 %RH` would be a reading the collector could not tell from a real one.

## 5. Battery

The node sends **millivolts and nothing else**. It has no history — it deep
sleeps, and its RAM does not survive — and giving it one would mean writing
flash daily on a device whose entire purpose is not to spend energy. The
collector concludes; see `src/power/BatteryModel.h`.

Voltage is read through a resistor divider, permanently connected. At 2×220 kΩ
that is about 9.5 µA, which is under a percent of the budget at one-minute
intervals and buys not having a MOSFET and a GPIO to switch it.

Three figures come out, and they become readings like any other:

| metric | note |
|---|---|
| `battery_voltage` | as sent |
| `battery_percent` | piecewise-linear lithium curve, 0 % at the LDO's floor |
| `battery_days` | linear fit over a fortnight of daily minima, or absent |

`battery_days` and not `battery_days_left`, because `SensorReading::metric` is
`char[16]` and a 17-character name would be stored truncated, silently, and
never match anything again — which is exactly how `humidity_ambient` shipped
broken. `tools/check_metric_names.py` exists because of that one.

**0 % is 3.4 V, not the cell's 3.0 V.** The node runs from a 3.3 V LDO, and an
LDO cannot regulate once its input reaches its dropout. The roughly 600 mAh the
cell still holds below that point is unreachable, and counting it would
overstate the remaining life by weeks.

**The daily minimum, not the average.** Terminal voltage moves with load and
with temperature, and a node on an unheated balcony swings several tenths of a
volt for reasons that have nothing to do with charge. One figure per day — the
lowest, measured under the radio's load — takes most of that out.

**The model refuses to answer more often than people expect.** Fewer than five
days of history, a flat trace, a rising one, or a slope inside the noise floor
all return "unknown", and the dashboard prints a dash. A dash is a true
statement; *412 days* extrapolated from four readings two millivolts apart is
not, and it is worse than the dash because a reader believes it. This is why the
warning fires on the percentage **or** the day count, either alone: a node whose
history was lost still has to warn before it dies.

### When it stops trying

A cell near the end does not fail cleanly: the transmit burst pulls it under
the brownout threshold, the chip resets, starts at once and does it again. So,
on a battery only (`node_espnow/src/PowerGuard.h`):

| | |
|---|---|
| measured under **3.2 V** (and over 2.5 V, below which the reading is not the cell's) | sleeps an hour without measuring or transmitting, looks again |
| after a brownout reset | sleeps an hour first |
| three crashes in a row | sleeps an hour, then one try an hour |
| a wake longer than 90 s | cut off; counted as unanswered |
| unpaired | sweeps on each of the first 30 wakes, then every 15 minutes; RESET starts over |

A node with no divider reads 0 V, "unknown", and is never stopped by the
voltage. The collector sees an ordinary offline node, its last voltage saying
why.

## 6. What this costs the collector

### Where a reading goes

Straight into `RemoteIngest`, the same mailbox `POST /api/ingest` writes to.
`RemoteNodeSensor` drains it on the ordinary sensor tick, so an ESP-NOW reading
gets the same calibration, the same outlier filters, the same ring buffer, the
same exporters and the same dashboard as a wired BME280. Nothing downstream
knows one arrived over a radio.

That reuse is why `FEATURE_ESPNOW_INGEST` implies `FEATURE_REMOTE_NODES`: the
mailbox and the plugin that drains it are where the readings live. It also
brings `POST /api/ingest` along, which is refused without a token.

### Which task does what

The receive callback runs on the WiFi task, where ESP-IDF's own documentation
says lengthy work is a mistake. So it validates the frame, sends the ACK, parks
the rest, and returns. Sequence numbers, the HMAC, the battery history, the
filesystem and the handoff to `RemoteIngest` all happen in `espnowIngestTick()`
from `loop()`.

**The ACK is the deliberate exception** — it is sent from the callback, because
the node is holding its radio in receive waiting for it and every millisecond
of that wait is battery. If that turns out to misbehave from inside the callback
on real hardware, the fix is a small high-priority task fed by the same ring:
the node tolerates tens of milliseconds, so a task hop is affordable. **This is
the one thing in the implementation most likely to need revisiting on a board.**

### Modem sleep

Forced off when this feature is compiled in, and asked at the point of use
rather than applied to the config once. That distinction is not pedantic: the
first version overrode the value inside the `platform_config.json` parser,
which returns early when the file has no `sleep` object — so the commonest
configuration of all, no sleep settings at all, kept the default of `true` and
reached exactly the state the override existed to prevent. `WIFI_PS_MIN_MODEM` breaks ESP-NOW
unicast, measured, while leaving broadcast working: pairing would succeed and
then no reading would ever arrive, with nothing in any log to say why. A
mains-powered collector indoors loses nothing by it.

### Flash

Measured on `xiao_esp32c3`, `firmware.bin`, against `app0` = 1,507,328 bytes:

| build | bytes | delta |
|---|---|---|
| baseline | 1,333,408 | — |
| `+FEATURE_REMOTE_NODES` | 1,339,984 | +6,576 |
| `+FEATURE_ESPNOW_INGEST` (implies the above) | 1,353,216 | **+19,808 total** |
| every optional feature on | 1,410,432 | 93.6 % of `app0` |

So ESP-NOW itself, its pairing and the ingest path add **13,232 bytes** on top
of the remote-node feature it reuses. About 8 KB of that is the ESP-NOW stack —
cheap because the WiFi stack underneath it is already linked — and the rest is
this code plus the mbedTLS HMAC it calls.

The everything-on build leaves 96,896 bytes of headroom. That is comfortable
but no longer generous, and it is the number to watch when the next feature
lands.

## 7. Expected life

| | one minute | thirty seconds |
|---|---|---|
| wake (~350 ms at ~60 mA average) | 8.4 mAh/day | 16.8 mAh/day |
| ACK window, early exit, ~8 ms average | 0.3 | 0.6 |
| deep sleep (~44 µA — the board, not the chip) | 1.06 | 1.06 |
| divider | 0.23 | 0.23 |
| **total** | **~10.0 mAh/day** | **~18.7 mAh/day** |
| from 4312 mAh usable | ~430 days | ~230 days |

At that scale the cell's own self-discharge stops being negligible: around 2 %
a month over fourteen months is roughly a quarter of the capacity. Expect
**10–11 months** at one-minute intervals and about seven at thirty seconds.

What the config document adds to that table: nothing on an ordinary wake. A
`DATA2` frame for a BME280 with battery is 39 bytes against `DATA`'s 24 —
microseconds of airtime at 1 Mbit/s. JSON is only ever touched on the wakes
where a config moves (§9). The two costs that are new are both bounded and
both conditional: a config fetch, about 0.001 mAh once per change, and the
hourly scan-plus-sweep while a collector stays unreachable, ~2 mAh/day for as
long as that lasts (§2). (A third, only against a collector too old to
answer the report a node sends after booting: that report repeated once per
64 wakes, ~0.04 mAh/day — §9.)

Every figure above is a calculation, not a measurement. Nothing here has been
run on hardware yet.

## 8. What is left

- The warning badge on the Kindle dashboard and in the web interface.
- A pairing button, so a second node does not need the collector power-cycled.
- Per-node keys instead of one shared key.
- Signal strength: `EspNowNode::rssi` stays 0 on Arduino core 2.x, because IDF
  4.4 hands the receive callback no signal information. The core-3 branch that
  reads it is written and compiled only by the probe environment.

## 9. Configuration over the radio, and what it costs

The contract is [`NODE_CONFIG.md`](NODE_CONFIG.md) §5; this is the node's side
of it, and the battery reasoning behind the shape.

### Pulling a config: one extra round trip, only on change

The collector cannot push: the node is asleep except for the milliseconds after
its own report. So the ACK carries a flag, and a node that sees
`EN_ACK_CFG_PENDING` stays awake a little longer, in the same wake:

```
DATA2 → ACK(cfg pending) → CFG_GET(0) → CFG[0..199] → CFG_GET(200) → … → CFG_ACK → sleep
```

A document is at most 1 KB, six 200-byte slices; a typical one is 500–850
bytes, three to five. Answered from the collector's receive callback, a slice
is a few milliseconds, so the whole exchange is tens of milliseconds of
receive at ~85 mA — about **0.001 mAh, once, in the wake after somebody
changed something**. There is no polling: the flag rides on an ACK the node
was already waiting for, and costs nothing when it is clear.

The node validates what it pulled with the same code the collector validated
it with (`src/nodecfg/NodeConfigValidate.h`), saves it to NVS only if it
passes, and answers with a `CFG_ACK` carrying `ok` or the refused field and
reason. A refused config changes nothing on the node.

Bounded in three ways, because the failure to design for is a collector that
sets the flag and then does not answer (`node_espnow/src/CfgFetch.h`):

| bound | value | why |
|---|---|---|
| per slice | max(`ack_window_ms`, 50 ms) | a slice is a bigger frame than an ACK; still a ceiling, left the moment the reply arrives |
| per wake | 400 ms (`NODE_CFG_BUDGET_MS`), or two unanswered requests in a row | six slices with room for a lost one; at 85 mA a spent budget is ~0.009 mAh |
| across wakes | after a failed attempt, skip the next 1, 3, 7 … 63 wakes' attempts | a collector that flags forever costs ~0.2 mAh/day instead of ~13 |

A wake that runs out resumes from offset 0 next time: the desired config may
have changed in between, and a node holding half of an old document is worth
nothing. A rev it already refused is recognised on its first slice and not
downloaded again — it repeats its refusal instead, in case the first
`CFG_ACK` was lost. Everything that decides this is a pure state machine
tested against a simulated collector in
`tests/host/test_espnow_node_cfgfetch.cpp`.

### Reporting a config

The node sends its document as `CFG_REPORT` slices on the first wake after a
boot or after pairing again (the collector then knows exactly what is
running, including a custom probe name it needs to label `DATA2` values) and
whenever it holds a local
edit (`local: true`). Either way it waits one reply window after the last
slice for the collector's answer — for a local edit "your local config is
now rev N", and it clears `local`; for the boot report just "it landed". The
radio delivering every slice is not proof: the collector reassembles every
node's report in one buffer, and after a power cut every node reports at
once, so all but one are dropped and must come again. A report that is not
answered stays owed, in RTC memory across deep sleep, and is retried with
the same backoff as a fetch.

The cost is one reply window per report, left the moment the answer comes
(a few milliseconds) — nothing a budget notices. Against a collector built
before it answered the boot report, the answer never comes and the node
keeps asking: once the backoff tops out, one report per 64 wakes, about
0.002 mAh each, ~0.04 mAh/day at one wake a minute. The owed boot report
never holds up a config fetch (it is skipped on the wakes the backoff
holds it); a local edit does, because it wins.

### The setup page

Holding BOOT after a reset (not through it: that is the C3's ROM download
mode) opens a WPA2 access point, `esp-node-XXXX`, serving the shared node
page from `src/nodecfg/NodePortalPage.h`. It is the one place the ESP-NOW key
can be typed — it is stored on the node and never sent anywhere. The radio's
ESP-NOW side is off while it runs; it closes itself after five minutes
without a request from the page (30 minutes at the most). A node that has never paired and has only the placeholder
key opens it by itself at power-on, since it cannot do anything else. Its
cost is irrelevant to the budget: it runs when a person is standing there.

The power-on check waits two seconds for the button, and only on a power-on
or a press of RESET — never on a wake from deep sleep, where two seconds would
cost more than the wake itself.

### A DS18B20

The one sensor whose reading costs time on every wake. At 12 bits the probe
needs up to 750 ms to convert, and it must be waited for: reading straight
after the convert command returns the previous conversion, which after a
power-on is 85 °C. Waited out in `delay()`, that is ~0.76 s at the C3's
radio-off idle, ~20 mA:

| | per wake | per day, one minute | per day, thirty seconds |
|---|---|---|---|
| `delay()` at ~20 mA | 0.0042 mAh | ~6.1 mAh | ~12.2 mAh |
| light sleep at ~0.2 mA (what the node does) | 0.00004 mAh | ~0.06 mAh | ~0.12 mAh |
| the probe's own conversion, ~1–1.5 mA | 0.0003 mAh | ~0.3–0.45 mAh | ~0.6–0.9 mAh |

Against §7's ~10 mAh a day, `delay()` would have taken a one-minute node from
about 430 days to about 270; light sleep adds under a percent. The probe's
own current, 3–5 %, is paid whichever way it is waited for. So in battery mode the wait is a light sleep (`waitConversion()` in
`main.cpp`, reached through `nodeSensorsSetWait()`): the probe converts from
its own 3V3 supply, the bus idles high on its pull-up, and the radio is not up
yet (`collectLive()` runs before `linkBegin()`). The wake-up is padded by 1/32
so the RTC clock's error cannot read the probe mid-conversion. Mains mode and
the bench build keep `delay()` — a pulse interrupt, an SDS011's UART and a USB
console do not run in light sleep — and so does the WiFi node, which shares
the sensor layer and keeps its radio associated.

Two other ways were weighed. A lower resolution on this node halves the time
per bit dropped, but 10 bits is 0.25 °C steps for still ~1.5 mAh a day. And
starting the conversion before deep sleep costs nothing awake, but sends a
temperature one interval old stamped as now, and has nothing to send on the
first wake after a power-on. Light sleep keeps the 12-bit reading, taken this
wake, for almost all of the saving. Like everything in §7, these are
datasheet figures, not measurements.

### A BH1750

The light sensor used to run as the collector runs it, in continuous
high-resolution mode, and that is wrong twice on a node that deep sleeps.
Every wake is a reset, so bring-up ran every wake and waited 200 ms for the
first measurement (up to 180 ms, ROHM BH1750FVI datasheet) in `delay()`. And a
continuous BH1750 never stops: it kept measuring at ~120 µA typical (190 µA
maximum) through every deep sleep, nearly three times the board's own ~44 µA.

On a sleeping ESP-NOW node it now runs in one-time mode instead. Bring-up only
checks that it answers, with a power-down command. Every read powers it on and
starts one measurement, which is waited out with the DS18B20 conversion,
through the same light sleep, for the longer of the two. The part then powers
itself down, at 0.01 µA typical. The reading is still one taken during this
wake.

| | per day, one minute | per day, thirty seconds |
|---|---|---|
| **before:** 200 ms `delay()` at ~20 mA per wake | ~1.6 mAh | ~3.2 mAh |
| **before:** measuring through deep sleep, 120 µA (190 max) | ~2.9 mAh (4.6) | ~2.9 mAh (4.6) |
| **after:** 186 ms light sleep at ~0.2 mA (nothing with a DS18B20, whose wait is longer) | ~0.015 mAh | ~0.03 mAh |
| **after:** one measurement, 120–180 ms at 120 µA | ~0.01 mAh | ~0.02 mAh |
| **after:** powered down, 0.01 µA (1 max) | ~0.0002 mAh (0.024) | ~0.0002 mAh (0.024) |

That is ~4.5 mAh a day down to ~0.03 at one-minute intervals. Against §7's ~10,
a node with a light sensor goes from about 300 days back to the table's ~430.
Mains mode and the WiFi node keep continuous mode, with its one wait at
bring-up (through `delay()`), because a node that stays up reads a fresh value
any time without waiting. `nodeSensorsEnd()` powers a BH1750 down before a deep
sleep either way, so a node switched from mains to battery does not take a
running sensor into its first sleep.

### Mains mode

`sleep: false` turns the node into a mains-powered one: it stays awake and
reports every `interval_s` from a delay loop, bringing the radio up for each
report and down after it (nothing listens in between; the node still starts
every conversation). The sensors keep running between reports, which is what
an SDS011 (thirty seconds of fan before a reading means anything) and a pulse
counter (it counts in an interrupt) need; the validator refuses both on a
sleeping node. Awake, the C3 draws tens of milliamps: this is for a USB
supply, not the 21700.

## 10. Firmware updates

The contract is [`NODE_OTA.md`](NODE_OTA.md) §4 and §5; this is the node's
side of it (`node_espnow/src/FwFetch.{h,cpp}`, `FwTrial.h`).

### Over the radio

The collector holds one `espnow-c3` image on its SD card and a list of nodes
that should run it. Same pull as a config: an ACK with `EN_ACK_FW_PENDING`
makes the node, after any config exchange, ask with `FW_GET`. The first answer
names the image (its id: four bytes of the ELF SHA-256, the same number
`esp_ota_get_app_description()` gives the image once it runs), its size, the
rollout's `attempt` and the battery floor, and decides:

| first answer | the node |
|---|---|
| the image it already runs | `FW_DONE(RUNNING)` — the collector marks it done |
| the (image, attempt) it rolled back from, or already refused | repeats that `FW_DONE`, downloads nothing |
| battery measured and under the floor (default 3600 mV, set on the collector) | `FW_DONE(LOW_BATTERY, mV)`, tries again on a later wake |
| collector busy with another node | nothing; a later wake |
| anything else | downloads it into the other OTA slot |

A node with no divider fitted reads 0 V, which is "unknown", not "flat": the
floor applies only to a measured battery.

The image is ~1 MB, about 6500 200-byte slices and 320 sector erases — tens of
seconds of radio at ~85 mA, roughly 1–1.5 mAh once per update. So one wake
spends at most `NODE_FW_BUDGET_MS` (20 s; 120 s in mains mode) or six
unanswered requests in a row, and how far it got stays in RTC memory for the
next wake, which carries on from there. A different image or a new attempt
starts over; a power cut does too. A collector that keeps failing is tried
again after 1, 3, 7 … 63 wakes, as for a config.

Complete, the node checks what is in flash — the head, the `NODEFW1` marker
(kind `espnow-c3`), the id — and `esp_ota_set_boot_partition()` checks the
image's own SHA-256. Any failure is `FW_DONE(BAD_IMAGE)` or `FLASH_ERROR` and
the running firmware is untouched. Otherwise: arm the trial, `FW_DONE(STAGED)`,
restart into it.

### The trial, and going back

The new image is on trial until its first ACK. It rolls itself back to the
previous slot after **ten unanswered wakes**: counted as starts in NVS (on a
battery every wake is a start; one after a crash counts four, so the third
crash in a row goes back) and as unanswered wakes in RAM (mains mode starts
once). If it never starts at all, the
bootloader already went back and the old firmware notices at boot. Either way
the old firmware answers the next offer of that exact (image, attempt) with
`FW_DONE(ROLLED_BACK)`, and the collector shows the target as failed; a Retry
there is a new attempt and a fresh try.

This does not rely on the bootloader's own rollback: Arduino marks every image
valid before `setup()`, so that only ever covers an image that dies first.

### From the setup page

The page's Firmware section uploads a `.bin` to `POST /update`. The node
streams it into the other slot with the same checks (ESP32-C3 head, `espnow-c3`
marker, fits the 1280 KB slot) and answers as §5 of the contract says; a
refused file is aborted and never bootable. Accepted, it restarts a second
later. A local update arms no trial — the person doing it is standing there —
and clears one that was running.
