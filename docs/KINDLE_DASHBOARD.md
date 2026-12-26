# Kindle dashboard (`GET /kindle`)

A weather panel for a 6" e-ink reader on the local network: outdoor and indoor
temperature from your own sensors, humidity and pressure, a 24-hour trend, and
a short forecast for the part a sensor cannot know.

Point the Kindle's experimental browser at `http://<collector-ip>/kindle`.

![The dashboard rendered at the target viewport](images/kindle-dashboard.png)

Rendered at 600×800 CSS px through a greyscale filter, which is how every
layout decision in this document was checked. It is the current page: a two-column
top block with no masthead — the outdoor headline and its grid on the left, the
clock and the indoor row on the right — three-hourly rules in the chart, the
month above the week strip, and the two manual repaint links in the footer. The page comes to **777 of the 800 px** available.

The figures are synthetic. The **stylesheet is extracted from the `KD_S`/`KD_N`
calls in `KindleDashboard.cpp`** at render time rather than kept as a copy, so
the picture cannot drift from the code on sizes, greys or spacing. The markup
and the strings around it are the preview's own — that half *can* drift, and
once did: a key row in an earlier render described a chart the firmware no
longer drew. Re-render after touching the markup, and read the two side by
side:

```bash
python3 tools/kindle_preview/preview.py hourly bg calm 600
node    tools/kindle_preview/shot.mjs
cp tools/kindle_preview/kindle.png docs/images/kindle-dashboard.png
```

The readings are seeded, so the same arguments give the same picture and a
changed PNG means a changed page. See
[`tools/kindle_preview/`](../tools/kindle_preview/README.md).

## Enabling it

```ini
build_flags =
    ${env.build_flags}
    -DFEATURE_KINDLE_DASHBOARD
    -DKINDLE_OUTDOOR_SENSOR='"outdoor"'
    -DKINDLE_INDOOR_SENSOR='"indoor"'
    ; optional, adds the forecast section
    -DMODULE_FORECAST_ENABLED
    ; see "When the panel repaints" below
    -DKINDLE_REFRESH_SEC=300
    -DKINDLE_REFRESH_MIN_SEC=60
    -DKINDLE_DATA_PERIOD_SEC=60
    -DKINDLE_FOLLOW_DATA=1
```

The two sensor names are instance ids from `platform_config.json`. Typically
`outdoor` is a remote node (see [`node/`](../node/README.md)) and `indoor` is a
locally wired BME280.

### The indoor sensor is usually on the collector, and that biases it

A BME280 bolted to the board running WiFi reads warm — a couple of degrees is
ordinary, more in a closed enclosure. Two consequences, and only one of them is
obvious.

**Temperature** is fixed with a calibration offset, measured against a reference
thermometer after the board has been running an hour:

```json
"calibration": { "temperature": { "offset": -2.5 } }
```

**Humidity is not**, and an offset cannot fix it. Relative humidity is relative
*to* a temperature: the same air reads lower RH the warmer the sensor measuring
it, around 6 % relative per °C. Correcting only the temperature reports a room
drier than it is.

So `BME280Sensor` also publishes **`humidity_amb`** — the RH implied by the
dew point, re-expressed at the true ambient temperature. The dew point is what
makes this work: it is a property of the air's absolute moisture and does not
change because the sensor measuring it is warm. With the temperature offset
above configured, the correction follows from it automatically.

**This page prefers `humidity_amb` and falls back to `humidity`.** A sensor with
no correction configured still shows a figure — and publishes no `humidity_amb`
at all, because there the two would be the same number:
`rhAtTempC(dewPointC(T, RH), T)` recovers `RH` exactly, which
`tests/host/test_psychrometrics.cpp` asserts. The metric appears once an
`ambient_temp_sensor` or a temperature calibration gives it something to do.

> The name is `humidity_amb`, not `humidity_ambient`. `SensorReading::metric`
> is `char[16]` and `make()` copies 15 bytes, so the longer name was stored as
> `humidity_ambien` and never matched a single `strcmp` — in `BME688Sensor`
> from the day it shipped. `tools/check_metric_names.py` now fails the build on
> a name that would truncate.

The best fix is still to get the sensor off the board: 10–15 cm of wire away
from the regulator, and none of the above is needed.

## What is set where

The split is not arbitrary: anything that changes what the page *is* costs
flash whether you use it or not, so it is chosen at build time; anything that
changes what the page *says* is runtime.

| Setting | Where | Why |
|---|---|---|
| dashboard on/off | `setup.h` / `-DFEATURE_KINDLE_DASHBOARD` | the whole renderer is compiled out when off |
| `KINDLE_OUTDOOR_SENSOR`, `KINDLE_INDOOR_SENSOR` | build flag | also names the four `TrendRing` series registered at boot |
| `KINDLE_REFRESH_SEC`, `KINDLE_REFRESH_MIN_SEC`, `KINDLE_DATA_PERIOD_SEC`, `KINDLE_FOLLOW_DATA`, `KINDLE_CLOCK_PIN_REFRESH`, `KINDLE_CLOCK_SYNC_GUARD_SEC` | build flag | they only set numbers in a `<meta>` tag |
| `KINDLE_PAGE_W` | build flag | rescales every size in the stylesheet |
| `KINDLE_LANG_BG` | build flag, and now only a **default** | see [Language](#language) — the setting below overrides it |
| language, face, weight, clock style, time/date/pressure format, which blocks are drawn | **the collector's web UI** | Settings → E-ink dashboard; see [Appearance](#appearance) |
| provider, key, lat/lon, outlook, interval | **the collector's web UI** | Settings → Modules → Weather forecast |

The forecast row is the part you will actually want to change after flashing —
coordinates, and whether the three columns step in hours or days — so it is a
module with a config schema like any other. Nothing about the forecast needs a
reflash.

The sensor ids are compile-time because `kindleTrackTrends()` registers them
with `TrendRing` once in `setup()`, before `ProcessingTask` starts, so that no
reading is missed. Making them editable at runtime means discarding 24 hours of
history on every save, which is a worse trade than editing one line and
reflashing on the rare occasion a sensor is renamed.

## The target

**Kindle Paperwhite 4** — 10th generation, 2018, model **PQ94WIF** — and any
other reader with the same 6" panel: 1072×1448 at 300 ppi.

> An earlier version of this document called PQ94WIF a 7th-generation 2015
> Paperwhite 3. That was wrong; it is the 10th generation. Nothing in the
> layout depended on it — both readers have the same panel — but the browser
> claim below did.

### It also suits a basic Kindle, by coincidence

**Kindle (7th generation, 2014)** — the entry-level model, 6" at **800×600 and
167 ppi**, 16 grey levels, infrared touch, Pearl e-paper, **no front light**.

Its panel *is* 600×800 at `devicePixelRatio` 1, so the default
`KINDLE_PAGE_W=600` maps one CSS pixel to one device pixel with no browser
scaling at all — the hairline softening the width knob exists to avoid does not
arise there.

And the two targets come out the same physical size. A Paperwhite spreads 600
CSS px across 1072 device px at 300 ppi, which is 0.151 mm per CSS px; the
Kindle 7 maps them 1:1 at 167 ppi, which is 0.152 mm. The page occupies the same
area of glass on both.

Two things are worse on it, though: Pearl e-paper ghosts more than Carta, so
`/kindle/clear` earns its keep; and with no front light a shelf dashboard needs
room light to be read at all.

Its firmware also predates 5.16.4, so the browser really is the old WebKit —
there the zero-JavaScript rule below is a requirement rather than a choice.

### Which reader the browser page is for

**Measured on a Paperwhite 4** (firmware 5.18.1.1, `GET /kindle/probe`):
`devicePixelRatio` 2, `screen` 536×724, and the ruler's 536 bar is the widest
that fits. That browser **ignores the viewport meta**: a page declared
`width=600` is drawn 600 CSS px wide in a 536 px window, cut at the right with a
scroll bar under it. So the page is no longer laid out at one build-time width
for every reader; each request is laid out at its reader's own screen size,
and the browser has nothing left to scale.

The width comes from, in order:

1. **`?scr=WxH`** on the address, in the browser's CSS px. The probe prints the
   `/kindle?scr=…` link for the reader it runs on; bookmark it, and several
   different readers can show the page at once, each at its own size.
2. **The Device setting** (`browser_dev` in `/api/kindle/config`, `KDEV_*`):
   Kindle 4/5/7/Touch/10 600×800, Paperwhite 1/2 758×1024, Paperwhite 3/4,
   Voyage, Kindle 11 536×724, Paperwhite 5/Signature 618×824, Oasis 2/3 and
   Paperwhite 12 632×840. Only the Paperwhite 4 is measured; the others are
   their panels at a plausible ratio, and auto or `?scr=` is what to trust there.
   **Auto** (0, the default and an older config's) has the page ask the browser
   for `screen.width`/`screen.height` once and reload with `?scr=`; a browser
   that runs no script stays at `KINDLE_PAGE_W`.
3. **`KINDLE_PAGE_W`**, the page this always drew.

The design is 600 × 800, so the page is **fitted**, not stretched: its width is
the smaller of the screen's width and three-quarters of its usable height, and
a wider screen gets it centred. The usable height is the screen's less
**`browser_bar`** (or `?bar=`), the CSS px the browser keeps for its own address
bar — 0 by default; about 110 on a Paperwhite 4 whose bar stays up.

`kdPx()` reads the width from `kdPageWRef()`, which `handleKindle()` holds for
the length of one render through a `KdPageScope`; every link and refresh on the
page carries `?rot=`, `?scr=` and `?bar=` on (`kdRotArg()`).

### Choosing the layout width

```ini
-DKINDLE_PAGE_W=600    ; default
```

Every size on the page is written as the figure it was tuned at for a 600 px
layout and passed through `kdPx()`, which rescales it to `KINDLE_PAGE_W` and
rounds. Proportions are identical at any width; only the pixel grid changes. At
600 `kdPx()` is the identity, so the default build is unchanged.

**Where 600×800 came from:** not a reported viewport. The page pins its own
layout width in the viewport meta, so the browser scales that width across the
panel's 1072 device px and the 1448 px of height follows the same ratio — at
600 that is about 1.79× and roughly **810 CSS px** of height, which is where the
800 px budget comes from.

**Why the width is a knob.** At 600 the browser scales the whole page by 1.79.
Type survives that — it is rasterised at the final size, not upscaled — but a
1 px rule becomes 1.79 device px and lands soft across two rows of pixels.
Laying out at the panel's own pixel count keeps hairlines on the grid.

Whether that helps depends on what the reader's browser reports for its
viewport and `devicePixelRatio`, which no amount of reasoning settles.

### `GET /kindle/probe`

Load it on the reader and read the numbers off:

- `innerWidth`, `innerHeight`, `devicePixelRatio` and `screen` — printed by the
  one piece of JavaScript in this whole feature, because those numbers are only
  knowable from inside the browser;
- the **user agent**, taken from the request header and printed server-side, so
  a firmware that runs no script still tells you which browser it is;
- a **ruler** of fixed-width bars needing no script at all: whichever bar
  reaches the right edge without overflowing names the value to build with.

| Value | Try it when |
|---|---|
| `600` | default; works on any firmware |
| `536` | the probe reports `devicePixelRatio` 2 |
| `1072` | the probe reports 1 |

Below 320 or above 2400 the build fails rather than rendering something that
was never measured. All three values above are checked at the device's viewport
before release: 778 of 810 at 600, 704 of 724 at 536, 1394 of 1448 at 1072, and
no horizontal overflow at any of them.

An earlier attempt at this got the chart wrong — the SVG kept its 600-px size
while everything around it scaled, which at 536 pushed the page 40 px wider than
the screen. That is the failure mode to watch for when adding anything with a
hard pixel size: it looks right at the default and only breaks off it.

### Why it is built for an old browser anyway

The Experimental Browser is WebKit, but *which* WebKit depends on firmware.
Older builds report a user agent in the 531–534 range — 2010–2011 vintage, with
no `fetch`, no `Promise`, no ES6, no flexbox, no CSS grid. Firmware **5.16.4**
modernised it on the 10th and 11th generation, so an up-to-date PQ94WIF would
in fact handle rather more than this page uses.

It is still built for the old one, because doing so costs nothing and the
alternative is a page whose correctness depends on the reader's firmware
version. So the page:

- is rendered server-side and needs **no JavaScript** to be read;
- lays out with tables and blocks, because those work on both;
- draws the trend chart as **inline SVG path data** — no canvas, no charting
  library, nothing to execute;
- reloads itself with fifteen lines of ES3, and with
  `<meta http-equiv="refresh">` where scripts are off. A meta refresh that finds
  the collector down leaves the reader on the browser's own error page, which
  never reloads: the panel stays dead after the collector is back. The script
  asks `/kindle/up` first, stays on the page it has while nothing answers, and
  from the second miss says so on a strip and fades the readings.

None of that is a sacrifice on this medium. A panel that repaints in full or
not at all has no use for a script that updates part of itself.

### It is read from across a room, not held

A Kindle on a shelf is not a Kindle in a lap, and the scale this page started
with was a lap scale: 10 px captions, 12 px section headings, a 14 px line under
the headline. At 167 ppi 10 CSS px is **1.5 mm of em** — about a millimetre of
cap height. At arm's length that is comfortable. From the other side of a room
it is a grey smudge, and the smudge was carrying the units, the axis, the day
names and the age of the forecast: everything that says what the big numbers
mean.

So the scale was **compressed rather than enlarged** — the small end grew by
about a third, the large end did not move at all.

| | was | is |
|---|---|---|
| captions (`.lab`), weekday names, outlook labels | 10–11 px | **14 px** |
| section headings (`.sec`), footer, chart key | 12–13 px | **15 px** |
| chart axis (`.ax`) | 11 px | **14 px** |
| the 24 h line under the headline (`.sub`) | 14 px | **17 px** |
| outlook temperatures, day numbers | 19 / 24 px | **22 / 30 px** |
| grid, indoor and forecast values | 26–31 px | **27–34 px** |
| headline, clock, first indoor value | 88 / 96 / 52 px | unchanged |

**The headline and the clock stayed put for a reason that is not taste.** The
top block is a content-sized two-column table and `.head` is
`white-space:nowrap`, so growing the hero takes width from the right-hand
column — at the widest headline the page draws, `-12.4° / 100%`, the indoor
degree sign fell off the end of its cell. They were also the two things already
legible from the far side of the room.

The height came out of the page's own white space rather than out of the
budget: the body padding, the three section rules, the week strip's cells and
the gaps under the headings each gave back a few pixels. What was left went
into the **chart, 200 → 220 CSS px** — the one block whose job is a shape
rather than a number, and so the one that spends vertical resolution well. The
page finishes at **778 of 800** in the busiest arrangement it draws, where it
finished at 762.

Two sizes were then pulled back a step by measurement rather than taste. At
29 px `1008 hPa` with a tendency arrow after it did not fit a third of the
left column, and `.cv` clips — so the arrow, the one glyph that says which
way the pressure is going, was the part that fell off; three across is 27.
And the daily outlook shows a *pair* of temperatures in an 88 px plate, where
23 px put the widest one the forecast can produce at 86 of those 88 with no
clip to catch it; the plates are 22.

### On the panel the same change buys much more

The panel had room the page never did. Its tiling is absolute coordinates
instead of a flow layout, and it stopped at **701 of 800** — 99 px of blank
screen under the footer, with every size on it chosen to fit above that line.
Both layout files were re-tiled from the top down to spend it; the footer now
finishes at 788.

Nothing had been checking that tiling. Fifty-five coordinates moved, and a
panel is the one renderer nobody can watch — a section drawn over its neighbour
comes back as a photograph, days later. So `tests/kindle/drive_dash.sh` now
asserts the whole chain on **both** panels, from the layout files themselves and
through the same `text_geom()` the renderer positions with: each section clears
the next, nothing runs past the bottom edge, and the footer has to come within a
twentieth of it. That last clause is the one that keeps the type large — a
layout stopping short of the edge has room it is not spending, and the suite
fails until it spends it.

## The top of the page

There is no masthead. The place name never changed and the date is carried by
the week strip at the foot, so the row was two lines of furniture standing above
the only two numbers the page exists to show. The top block is the masthead.

It is **two columns**. The outdoor readings on the left, the clock and the
indoor row on the right, with a hairline between them.

### Eleven named places

The page began as six hardwired readings, which is a fine dashboard for exactly
one hardware configuration — and this firmware has twenty sensor plugins between
them producing twenty-nine distinct metrics. The cost was not only the metrics
it could not show; it was the ones it insisted on, so a BMP280 outdoors rendered
a humidity dash forever in a space nothing could use.

The fix went too far the other way for a while. The page became a free list of
readings that packed themselves into rows, which could show anything and
therefore had no shape: a different page every time a sensor went quiet.

So the layout is fixed and the CONTENT of each place is the reader's. There are
eleven, always in the same spot at the same size:

```
┌────────────────────────────────┬──────────────────────────────┐
│ «outdoor heading»              │            17:40             │
│                                │ ──────────────────────────── │
│   HERO / BIG                   │ «indoor heading»             │
│   24 h low-to-high · age       │           IN2      IN3       │
│                                │  IN1      44%       42       │
│                                │                              │
│   G1     G2     G3             │                              │
│   G4     G5     G6             │                              │
└────────────────────────────────┴──────────────────────────────┘
```

Each place names a sensor, a metric, an optional caption, how many decimals,
switches — bold, show the unit, always show the age, show the pressure
tendency, **extra bold** (the bold face drawn twice a hair apart on the panel,
weight 900 in the browser; on a black plate the panel draws it once, since a
second white pass only smears into the black), **inverted colours** (white on
a black plate the size of the place) and the 24 h line below — and **how
dark it is drawn**: black, dark, mid or light grey. Four
levels rather than a colour picker, because the panel has sixteen real grey
levels and the ones worth having are the ones far enough apart to render solid,
which is what the page's palette already is. Set under Settings → E-ink dashboard; stored in
`/config/kindle_slots.json`, not in `config.bin`, so adding a field costs no
migration. `src/web/KindleSlots.h` is the model and has no Arduino in it, which
is what lets `tests/host/test_kindle_slots.cpp` exercise the defaults, the
captions and the closing-up on the build host.

**A reading that stops coming keeps its place.** Each place holds the last value
it was given (`src/web/KindleLast.h`), not whatever is still in the web ring: the
ring is about two and a half minutes long on a C3, so a sensor on a five-minute
interval used to be off the page more than half the time. From
`KINDLE_OLD_SEC` (30 min) the age follows the caption, and from
`KINDLE_GONE_SEC` (3 h) a dash is drawn for the number. `/api/kindle/slots`
answers 503 until the stored places have been read, so that an editor opened
too early cannot save the built-in ones over them.

**An alert that is firing is on the page too**, wherever the reading it is about
is. Its place turns white on black and its caption says the rule's limit
(`PM2.5 > 25`); the headline and the value beside it, which have no caption, say
it in the group's heading. A rule about a change says the change and its window
(`hPa -3.6/3h`). When it is what the chart draws, a black plate stands by the
chart's heading and a dashed rule crosses the plot at the limit, if that is on the
scale; a change has no such line. A rule with several conditions marks the place
of each reading it watches. Snoozed and switched-off rules say nothing, nor does a rule whose
sensor has gone quiet (`AlertEngine::firingRule()`, `kdAlertFor()`). There is
nothing to set: the rules are the ones on the Alerts page. The panel learns of an
alert with its next data fetch (`DATA_EVERY`, 5 min) and then redraws the whole
page once (`ALERTS`).

**A rule with the Kindle action puts its name across the top** for as long as it
is firing: white on black in place of the outdoor heading, where the panel says
that the collector does not answer, with what its first condition measured (or how
long its sensor has been silent) at the right when there is room (`ALERT_MSG`, `ALERT_SUB`, `banner()`). With several
rules it is the two newest names and how many more there are. An outage takes the
strip's place, and the battery badge, which stands on the same line, waits. The
browser page writes the same words on the heading's own line. A change of the
names redraws the page as above; the number follows the readings
(`AlertEngine::showing()`, `kdBanner()`).

**An empty place is skipped and the ones after it close up.** That is the BMP280
case and the reason any of this exists: no humidity reading, no humidity in the
grid, no hole where one used to be. It is also how "three indoor fields, or two"
is a setting rather than a mode — leave IN3 unconfigured and the other two
spread.

### HERO and BIG share a line

`8.4° / 71%`, on one baseline, the second at half the size, under a single
heading. They are usually one measurement of one parcel of air at one instant,
and a line break between them puts a paragraph boundary through a single
reading.

The line under them is the **24-hour low-to-high of the hero's own metric**,
plus how old the reading is: `-2.4 до 15.3° · 3 мин`. It is composed on the
collector, by `kdSubLine()`, so the wording, the unit and the rounding are the
page's and not each renderer's, and it is set in the page's mid grey rather than
its dark one — it is context for the number above it, not a reading in its own
right. Switch it off with the region's **Shown** switch, on the
*24-hour low-to-high* row.

The pair is the one thing on the page that must not reflow, so it is `nowrap`
with the overflow hidden, and the sizes were measured against the widest it
gets: `-12.4° / 100%`.

### The grid and the indoor row

The same shape at two sizes: **caption above, value under it**. A caption on the
value's own line would be denser, and it also makes every cell a different
width — six captions of different lengths put six numbers at six different x.
Above the value they all start at the cell's left edge.

**Every row divides its own width by its own count.** The cells that survived
are spread across balanced, full rows. Two readings are two halves, not two of
three thirds with the last one white; four are two rows of two, not three and a
lone cell. Which rows, and how large, is the layout's — see
[The layout follows what is on the page](#the-layout-follows-what-is-on-the-page):
two readings with height to spare go one under the other, because that sets
them larger than side by side.

The indoor row gives its **first field more of the width** — what it needs to
be set larger, measured, with each other field keeping at least room for its
caption — and that first field carries **no caption** at
all — the heading directly above already names the room, and a "TEMP" under it
says nothing the degree sign has not. The line it gives back is spent on type.
The other two hang their captions in the space it does not use and sit on its
bottom edge, so all three values line up along one edge rather than along their
tops.

### Units are footnotes

Degrees and per-cent set tight against the number, everything else after a
space: `8.4°`, `71%`, `1008 hPa`. The unit is drawn at four tenths of its
number's size, and the degree rides at the cap line rather than on the baseline,
where at that size it reads as a lower-case o.

The shell renderer draws each of those as a separate FBInk call, because FBInk
draws one size per call — so the x of each piece depends on the width of the one
before it, and FBInk will not say what that width was. `kdAdvanceMille()` on the
collector measures them and sends the widths in thousandths of the type size;
`${#var}` in the shell would have been wrong twice over, since it counts bytes
("ВЛАГА" is five letters and ten of them) and a digit and a full stop are not
the same width anyway.

### The low-battery badge

A build with `FEATURE_ESPNOW_INGEST` can have battery nodes outside, and a node
whose cells are running down stops reporting without saying anything first. The
page it stops appearing on is the one that ought to warn about it, so when
`espnowAnyBatteryWarn()` is true a badge is drawn at the top right of the
outdoor block, level with its heading:

![the badge](images/kindle-battery-badge.png)

Three decisions, all of them about the medium:

- **It is drawn, not typed.** Inline SVG rather than `🔋` or `⚠`. The reader's
  font is whatever its firmware ships and Cyrillic coverage already varies
  between them; a warning glyph that renders as a box is worse than no warning,
  because it reads as a rendering fault rather than as a flat battery.
- **It is inverted.** A solid black plate with the battery and the exclamation
  knocked out of it in white. The rest of the page is light, the panel has no
  colour to spend, and on a greyscale screen a small mark is loudest when it is
  cut out of a dark field.
- **It floats.** `.bw` is `float:right`, not flex — the same reason the whole
  page lays out in tables. It also means the badge costs no height: the page
  measures 777 px of the 800 budget with it and without it.

Its geometry goes through `kdPx()` like everything else, so it scales with
`KINDLE_PAGE_W` down to a Kindle 4's 536 px. The condition is
`batteryWarningActive()`, which asks the ingest layer the same question the web
interface asks — one rule for "low", not two that can disagree.

A build without the radio compiles the badge out entirely; there is nothing on
that firmware that could be low.

### Language

**Settings → E-ink dashboard → Language.** It covers the browser page and the
FBInk panel together, because they are one design rendered twice and nobody
reads one in English and the other in Bulgarian. No reflash.

```ini
-DKINDLE_LANG_BG    ; what that setting DEFAULTS to; omit for English
```

It used to be the build flag alone, on the argument that a single-language
build pays nothing for the other and nobody needs to change the language
without a reflash. The second half of that was wrong: the device is a panel on
a wall, its reader is not the person who built the firmware, and "reflash to
read it in your own language" is not an answer. Both wordings are compiled in
now — about a kilobyte of flash across the whole page, and nothing of RAM.

`KLANG_AUTO` is **zero**, which is what an older config's reserved byte reads
as, so a device that upgrades into this keeps saying whatever its firmware was
built to say until somebody chooses otherwise. An unrecognised byte resolves
the same way: a value out of storage is not a promise.

Three things follow from the language being a setting rather than a constant,
and each was somewhere the old design could quietly stay in the old language:

- **`KD_T()` is a call, not a macro that picks a literal.** It can no longer be
  pasted between string literals — `"a" KD_T("b","c") "d"` was compile-time
  concatenation and is now a syntax error, which is a good way for this to fail
  rather than a bad one.
- **The metric label table carries both languages per row** (`labelEn`,
  `labelBg`) and asks when it is read. A table initialised once cannot hold a
  setting.
- **The forecast stores the weekday as a number, not a name.** It is fetched
  every few hours and read every few minutes, so a name written down at fetch
  time is a name in whichever language was set then — switching to Bulgarian
  would have left three English weekdays under a Bulgarian page for up to six
  hours.

What it does *not* translate: the names you have given your places (your text,
drawn as you typed it) and the weather provider's own summary.

The weekday names come from tables in `DashboardStrings.h` rather than from
`strftime`: the C locale would give English names whatever the setting, and
newlib on this part has no `bg_BG` to switch to.

Cyrillic depends on the reader's fallback font. The page declares UTF-8 and
names the device's serif faces first, but Bookerly's Cyrillic coverage varies
by firmware — if Bulgarian shows boxes, that is the font, not the encoding.

**On the panel, the language needs nothing at all.** Every string the FBInk
renderer draws arrives in `/kindle/data`, so it follows the collector's setting
on the next fetch. What the reader has to say by itself — the tap menu, the
status line, that there is no connection — goes by the `LANG` the last payload
carried, and is English before first contact, on a panel where nobody has set a
language yet. `settings.sh`, which runs from KUAL, stays in English.

### The greys

The palette is `#000 #444 #777 #aaa #d8d8d8 #fff` plus two panel washes.

An earlier version of this page was pure black and white, on the reasoning
that "16-level e-ink dithers mid-greys into visible noise". That was
over-cautious and made the page poorer. The panel has **16 real grey levels**;
the dithering worth avoiding comes from gradients and from tones too close
together, not from flat, well-separated fills. Spaced this far apart, each
tone lands on its own level and renders solid.

The min/max band was originally hatched for the same wrong reason. With a flat
wash doing the job, the hatch was texture over texture — two bands that nearly
touch read as one muddy mass — so it is gone.

The two chart lines are still told apart by **dash pattern as well as** shade,
because redundant coding costs nothing and survives a panel with its contrast
turned down.

## The layout follows what is on the page

The page used to be two hand-measured layouts, ordinary and standalone, and
everything else was a fixed coordinate. Switch the week strip off and its 88 px
stayed white; put two readings in the grid and they sat on one row with an
empty one under them, at the size four would have had.

**`src/web/KindleFlow.h` works the layout out on every render**, from what is
on the page: which sections are on, whether there is a forecast, how many
places have a reading and how wide the widest thing each can print is. The
answer goes to both renderers — to the browser page as a block of CSS after
the design's sheet, to the FBInk panel as `LY_*` keys in `/kindle/data` — so
the two cannot disagree about where a thing is.

1. **The sections below the readings are fixed and stacked from the bottom**:
   footer 36, week strip 88, forecast band 124. One that is not on the page
   gives its height back.
2. **The room left goes to the readings first, then to the chart.** The top
   block takes height only while it turns it into larger type — the headline,
   the clock and the captions grow together up to the standalone page's sizes,
   a sixth larger, where the width of their column stops them. Whatever is
   left makes the chart taller (`/kindle/graph.bmp?h=N`). With the chart off
   the readings take all of it. On, it is always drawn: with nothing
   recorded yet it is drawn empty — the grid and the hour axis, no
   scale down the side, and "The record fills as readings arrive."
   inside the plot — so the page does not change shape when the first
   reading lands. For its first two hours the chart is the last two
   hours in five-minute buckets (`TrendRing::recent()`, axis in minutes,
   "Last 2 hours"), so a line appears five minutes after the first reading;
   from the third hour it is the 24-hour chart.
3. **The grid tries every way of breaking its readings into rows** and keeps
   the one that sets them largest, all at one size. Rows share the height, and
   each is centred in its share, so there is no white row at the bottom.
4. **The indoor row is set on one line, or the first field on a line of its
   own and the others under it**, whichever is larger.
5. **Sizes come from the widest a reading can get, not today's value**: a
   temperature is sized for a sign and two digits, a humidity for 100, a
   pressure for four digits of hPa. The layout does not jump when a reading
   crosses 10 or 1000.

| on the page | top block | chart |
|---|---|---|
| everything | 20…282, as before | 220 |
| no forecast | 20…404 | 222 |
| no week strip | 20…369 | 221 |
| no chart | 20…552 | — |

**The browser page draws the same layout.** Its sections are a little taller
than the panel's (caption lines, rule margins, the footer's two buttons), so
the page takes that difference out of the chart — or out of the top block when
there is no chart — and stays inside 800 px whatever is switched off. The
`body.sa` rules are no longer applied by this firmware; they stay for
`tools/check_kindle_parity.py`, which still holds the standalone overlay a
panel on an older collector draws.

**The panel lays `LY_*` over its layout file**, names from a fixed list
(`FLOW_KEYS` in `kindle/update_dash.sh`) and digits only. A collector too old
to send them sends no `LY_GR_H`, and the panel draws the file's page as it
always has; a script too old to know them ignores them and draws from the file.
A layout that moved asks for a full repaint, as the standalone page does.

**The settings preview computes it too.** `www/js/kindle.js` carries the same
rules so the preview shows the page before anything is saved;
`tools/check_kindle_flow_parity.py` runs both over every combination and fails
CI on the first number they disagree on. `tools/kindle_preview/preview.py`
takes `chart=0 fc=0 week=0 grid=N in=N` to render any of them.

### The clock can be switched off

The clock is a switch in the region list like the chart and the week strip.
Off, upright, the indoor row moves up to the outdoor heading's line and takes
the clock's height; with the indoor row empty too, the outdoor grid takes the
whole width. It is kept out of `showFlags` in the config (`clockOff`, and
`clock` in `/api/kindle/config`) so that a config from before the switch, and
a settings page from before it, both read as "clock on".

### The reader's clock

The FBInk panel draws its clock from the Kindle's own time, every minute, with
or without the collector. `/kindle/data` carries `TIME_UTC` (the collector's
time, only once NTP or the RTC has given it one), `TIME_OFF` (its zone,
daylight saving included, in seconds east of UTC) and `SYNC_DAYS` (**Set the
Kindle's clock**, `clock_sync` in `/api/kindle/config`: days, 0 never, 1 by
default). The script shows the time in `TIME_OFF`'s zone and sets the Kindle's
system and hardware clocks from `TIME_UTC` once every `SYNC_DAYS` days —
`CLOCK_SYNC` in `dash.conf` overrides it — or, unless that is never, at once
when the two are more than ten minutes apart. Only a payload fetched that minute sets the clock; the
cached one never does. The last setting is remembered in `clocksync` beside
`dash.conf`.

### The week strip and the dividing lines

**Week strip** on the Whole page tab sets what the strip holds and how its
cells are drawn; the strip itself is still switched on and off in the Zones
tab (`KSHOW_WEEK`).

- `week_forecast` in `/api/kindle/config`: 0 the calendar week, 1 the next
  seven days' forecast (tomorrow first: today is already in the headline
  above), each cell the weekday, the condition
  and the high over the low, in the calendar's cells and its month heading's
  height. It needs the forecast module and a forecast no older than six
  hours; otherwise the calendar is drawn. While it is there, the forecast
  band's outlook columns show the +3 h steps whatever the module's outlook
  setting is, so the page does not show the same days twice. Open-Meteo
  is asked for nine days (today, the seven, and one spare for a forecast
  fetched before midnight) and fills every cell; OpenWeatherMap's free tier
  stops after five days, and the last cells keep only their weekday.
  `/kindle/data` sends `WK_FC=1`, `WF_NOW=-1` (no cell is today; without it,
  from an older collector, the panel frames the first cell as before) and
  `WF<i>_NAME/_ICON/_HI/_LO` with their widths.
- `week_style`: 0 filled (grey cells, the weekend darker, as before), 1
  outlined, 2 only today marked, 3 minimal (today underlined, its date bold).
  The forecast marks no cell, since none of its days is today, and shades
  its weekend as the calendar does (`WF<i>_WE=1`): darker cells in the filled
  style, with the icons grounded on them (`fc_<code>_<size>d.bmp`, ground
  `WK_WE_PEN` in update_dash.sh), and a darker weekday name in the others. The panel's unfilled styles use the white-ground icons
  `fc_<code>_<size>w.bmp`. Sent to the panel as `WK_STYLE`.

**Dividing lines** set the rules between the sections and between the two
columns, on both renderers: `rule_weight` 0..2 (1, 2 or 3 design pixels,
scaled to the panel, so thin is 1 px at 600 × 800 and 2 px at 1072 × 1448),
`rule_ink` 0..3 (light grey, mid grey, dark grey, black; the line under the
clock is one step lighter) and `rule_style` 0..2 (solid, dashed, dotted).
All three 0 is the page as it was. The panel gets `RULE_PX`, `RULE_INK`,
`RULE_SOFT` and `RULE_STYLE`, and draws a dashed or dotted rule as a small
BMP it writes once into its temp directory and then reuses.

The two settings live in `KindleConfig::weekStyle` and `KindleConfig::rules`,
two of the old reserved bytes, so an older config reads as the old page.

### How large the readings are

Every reading in the outdoor grid and the indoor row is set as large as its
room allows, never larger than the headline. One grid reading alone used to
stop at six tenths of the headline, and one indoor reading at eight tenths,
which left most of their row white.

"The room" is worked out with every figure at 0.62 of the type size, wider
than the 0.5 the panel script places units by: the page's fallback font and
the panel's bold faces have figures that wide, and a four-figure pressure
sized by 0.5 was cut at its cell's right edge.

The headline and the value beside it share one line in a 270 px column, and
"23.5° / 1013 hPa" does not fit it at 88 and 44. The value beside the
headline keeps its size and the headline gives way. The value is sized for
two figures, "00%", so "5%" and "37%" are one size: 52 on the ordinary page,
57 as the page grows (it was 44 and 48, and read as a footnote from across a
room). The headline, by what it prints, takes what is left, down to 40: 71
for "21.7°", 62 for "-38.8°", and 88 for "8.4°", which fits as it is. Only a value wider than it was sized for ("100%" in fog) makes the
two give way in turn, down to 28 for the value. The humidity used to give
way first, and "21.7° / 37%" took it down to 28, where it could not be read.

On the panel the unit, the slash and the second value go after the figures
as the face actually draws them: the script reads the advances of 0-9, '.'
and '-' out of both TrueType files (the clock's `clock_metrics()`), and only
falls back to the collector's estimate — figures at 0.62 em, wider than any
of the Kindle's faces — for a character it could not read.

The indoor row keeps the unshrunk headline size as its limit.

The indoor row, upright:

- one reading stands alone, centred in the column;
- two share a line, the second at six tenths of the first and on its bottom
  line;
- three are two columns: the first large on the left, the other two one above
  the other beside it, the lower one on the first one's bottom line. The
  panel gets `IN_COL=1` and `IN_VAL3_Y` (the lower one's top); `IN_VAL2_Y` is
  the upper one's. Only a panel script that asks for it with `?col=1` gets
  this layout: an older script would draw the column's two readings side by
  side in its width, so it gets the one line. When three readings are too
  wide for the column, they stay on one line too. The two in the column are
  at six tenths of the first, or down to half of it when that is what lets
  the first one grow: held at six tenths, their column decided how large the
  first could be, and it stopped well short of the room it stands in.

The first indoor reading is sized closer to what it prints, like the
headline (`kdFlowFirstInAdvance()`): an indoor temperature there keeps room
for two digits but not for the minus sign every other temperature on the page
is given, because a room does not reach it. It is still not sized by the
reading's sign, which would re-lay the row each time an unheated room crossed
zero: -9.9 and 21.0 give one layout, and only below that is what it prints
wider than the room kept for it. Any other metric in that place, such as a
dew point, which a heated room takes below zero all winter, is measured as
everywhere else. Together the two took the ordinary page's three-reading row
from 62 to 72 px (111 to 129 on a 1072 × 1448 panel), and two readings from
61 to 67.

On the landscape page the indoor row is too short for two readings one above
the other, and all three stay on one line.

**Size of the readings** on the Whole page tab turns each group down from
that: `out_size` and `in_size` in `/api/kindle/config`, per cent of the most
that fits, 100 (the default), 90, 80, 70 or 60. They are one byte,
`KindleConfig::metricSize` (the grid's step in the low four bits, the indoor
row's in the high four), the last of the old reserved bytes; 0 is an older
config's and means as large as fits.

### On its side: the landscape page

**Rotation** (`rotation` in `/api/kindle/config`: 0, 90, 180 or 270 degrees
clockwise) turns the FBInk panel's page. The browser page at `/kindle` has a
rotation of its own, `page_rotation`: -1 (the default, and what an older
config holds) follows the panel, and 0/90/180/270 turn it independently, so a
browser on one device can stand one way while the FBInk panel stands another.
`?rot=` on either request still wins over both. 180° is the ordinary page upside down. 90° and 270°
are **the landscape page, 800 × 600 design pixels**, laid out by
`kdFlowLand()`:

| row | what is in it |
|---|---|
| top | the clock, and the week strip beside it (either alone is centred or full width; neither, and the row is gone) |
| middle | the outdoor headline and grid with the indoor row on one line under them, 300 px wide; the chart beside them, the height of the band |
| band | today's forecast and **five** outlook columns (three upright) |
| footer | as upright |

The headline is sized to the largest it can be while the grid still sets at
the upright page's sizes. The panel is scaled by its SHORT side, so the 1072 ×
1448 Paperwhite draws the same page at 1448 × 1072.

The browser page (`/kindle`, or `/kindle?rot=90` to try one) is drawn upright
in a box the size of the turned page and rotated with `-webkit-transform`.
The FBInk reader turns its framebuffer instead and draws in the turned
coordinates: `/kindle/data` sends `RES_W`/`RES_H` swapped, `PAGE_ROT`, and the
landscape page's x positions as `LY_*` keys as well as its heights; the chart
image is fetched as `/kindle/graph.bmp?h=H&w=W`. The reader can override the
collector with `ROTATE=` in `dash.conf`, sent as `?rot=`.

### Read from a wall: the wall page

The desk page's headline shares a 270 px column with the clock's, so it
cannot pass about 77 px whatever is switched off: a section that gives its
height back gives it to the chart, or to air. **Read from** draws a page that
spends the width instead, laid out by `kdFlowWall()`. The FBInk panel and the
browser page are set apart, as their rotations are: `page_style` and
`web_style` in `/api/kindle/config`, each 0 for a desk (the default, and what
an older config holds) or 1 for a wall.

| row | what is in it |
|---|---|
| top | the outdoor headline and the value beside it across the whole page, up to 160 and 96 px, and the line under them |
| middle | the grid on the left, 352 px, laid out by how many readings it has (below); the indoor readings one under the other on the right, the first with no caption, the others at seven tenths of it |
| band | the clock (124 px), and beside it the forecast: the condition word in place of a heading (up to 24 px, smaller for a long word), a 100 px icon under it with the wind and the age beside it in three lines, and the day's high and low under the icon (up to 54 px, by what they print). Either alone has the band to itself |
| footer | as on the desk page |

**The grid is laid out by how many readings it has**, not by a search for
the largest: two one under the other, four 2 x 2, six three rows of two, an
odd one alone on the last row. Each is then as large as its cell allows, all
at one size and never above the headline. Two readings come out at about 95 px;
four or six with "1010 hPa" among them at about 66, the width half the column
leaves for the widest.

**A grid reading's unit goes on its caption's line**, "PRESSURE / hPa", and
the value is its figures alone, which is what lets them be that large: the
collector takes the unit off the value before the layout sizes the grid
(`kdWallUnits()`) and sends it as `Z_<zone>_CAPUNIT`; a tendency arrow goes
after it. ° and % stay on the value, where they read as part of it. The
captions are 22 px. The slash beside the headline is black, as the captions
are, 28 px after the headline's degree and about as far before the second
value (`SLASH_W` 54). Hairlines in the rules' ink separate the grid's places:
across at the middle of the air between two rows, and down 8 px left of a
row's second cell.

**The chart's switch draws the outdoor line behind the headline** on this
page, which has no chart: the last 24 hours' mean, light grey and 5 px thick,
across the headline's row. The panel fetches it as
`/kindle/graph.bmp?line=1&w=…&h=…` when the payload says `HERO_LINE=1`, and
draws it before the figures; the browser page shows the same image,
stretched over the row.

**Every line is drawn after its place's plate.** An inverted place asks for
its line with `&inv=1`, which comes back mid grey on black rather than light
grey on white, so the black plate no longer hides it. The panel keeps each
image as `line_<PLACE>_<w>x<h>_<inv>.bmp`, so a place that changes size or
colour fetches a new one rather than drawing the old one.

**A grid place's own 24 h line** works the same way, for any reading: tick
*24 h line on the wall* on the place (`KSLOTF_LINE`). The payload says
`Z_<PLACE>_LINE=1`; the panel fetches `/kindle/graph.bmp?line=1&z=<place>&w=…&h=…`
as wide as the cell less its gutter and as tall as the figures, and draws it
behind them; the browser page puts the same image under the value. So PM2.5
and PM10 can carry a line as the outdoor temperature does.

The headline's row is as tall as the largest headline, whatever this one
came out at, and the headline stands on its foot, so a reading that gains a
figure does not move everything under it. The chart and the week strip are
not drawn, whatever their switches say: a line one pixel wide does not read
at three metres, and the room they took is the room the readings want. The
captions and the line under the headline are black, every value is bold,
the value beside the headline is black rather than #444, and the rules are
the heaviest black ones unless they have been set.

**The grid's readings sit in the middle of their cells**, figures and
captions, and so do the indoor values and the forecast's condition word. The
indoor heading and captions stay at the column's left edge. The panel centres by the
widths the collector sends (`Z_<zone>_VADVW`, `_UADVW` and `_LADVW`,
`FC_SUMMARY_ADVW`).
On the wall page the panel centres a caption at 115 % of the collector's
estimate, Bookerly's width, as the grid's arrow has always been placed.

**The footer shows the WiFi signal**, on the panel only: five bars filled by
strength (the link level in `/proc/net/wireless`, as dBm or as percent; −55
dBm and better is five, −86 still one, weaker none) and the network's name,
ten type sizes left of the status and cut, by letters, to the room before it.
The name comes from the Kindle's own `com.lab126.wifid`, else `wpa_cli`; the
collector is not asked. On a collector's own access point it is not drawn:
the footer's note already names that network, and is long enough to meet it.

Upright only: turned to 90° or 270°, the page is the desk one on its side.
The FBInk script asks for it with `?wall=1`, and only a script that does gets
it (`WALL=1`, `HEAD_W`, `HEAD_RULE_Y`, `IN_VCOL`, `SEP_Y`, `SEP2_*`, and the
forecast's `FC_*_X`, `FC_*_SZ` and `FC_TEXT_W` as `LY_*` keys); an older
script keeps drawing the desk page. Its clock is inside the forecast's
rectangle, so the forecast tier draws it again. The tiers are the desk
page's: the readings above the band, the clock's own rectangle each minute
and the forecast each repaint only themselves, without flashing, and the
whole screen flashes only on the full tier (`FULL_EVERY`).

## Appearance

Everything above describes the page as it is drawn out of the box. Some of it
can be changed afterwards, from **Settings → E-ink dashboard** in the
collector's web interface — the page itself has no settings and never will,
because it is served to a browser with no JavaScript and sometimes no touch
panel, and a form there would be a worse version of the one that already
exists.

### The panel is that page's index

**It configures a picture, so it shows the picture.** The panel is drawn beside
the form at its own 600×800 coordinates — the ones in
`kindle/layout/600x800.conf`, so the preview and the FBInk panel cannot drift
on where a thing sits — and it is drawn from the values *in the form* rather
than the ones on the device. Every question the form asks (what does Bold do,
how tall is the boxed clock, did switching that region off leave a hole) used
to be answerable only by saving, walking to the reader, and waiting for it to
repaint.

**And it is the navigation: tap a region and that region opens.** Everything
about it is then in one place — whether it is drawn, whether its figures are
heavy, and which reading fills it.

That replaced three lists and then a table. A grid of nine checkboxes headed
*Weight*, a grid of eight headed *What is drawn*, and a card of eleven
place-editors: three different namings of the same regions, in three different
orders. "The grid" was in two of them and meant the same thing. The forecast
was in one and could not be configured from that page at all. The table that
followed fixed the naming and the order, and kept the split that mattered
most: a region's two switches were in it, and the reading that filled the
region was eleven always-open editors further down — about a hundred controls
in one scroll, **saved by a different button**.

| On the row | |
|---|---|
| the region's name, and one line saying where on the panel it is | |
| **Shown** | its `KSHOW_*` bit, or *Always* for one that cannot be turned off, or *Module* for the forecast, which is a build-time feature rather than a setting |
| **Bold** | its `KBOLD_*` bit, or a dash for a region that has no weight of its own |
| a summary | the reading that fills it, or how many of its places are filled |

**The two switches stay on the row, not inside the part that expands.** Whether
a region is drawn at all is the thing worth seeing without opening anything —
and it is what keeps every mask bit in the DOM for one walk to collect. A page
that rendered them only for the open region would save whatever the others
happened to be last time.

Every `KSHOW_*` and every `KBOLD_*` bit appears exactly once, which is what
makes the mapping checkable by eye against `src/core/Config.h` — and what
`tests/web/drive_kindle_page.py` asserts by counting the checkboxes by id
prefix rather than by container.

The last two rows are not regions. **Captions** and **Units** are the two
things that appear inside every region and own a weight bit each, so they sit
under a heading of their own rather than reading as places on the panel. The
**pressure tendency arrow** sits with them: it is a modifier on whichever place
holds a pressure reading, and its switch is the master for all of them — which
is why none of the three has a hit target on the preview. There is no one place
on the panel to point at.

**The hit targets do not overlap.** The headline's number and the value beside
it share a baseline on the real panel, and targets drawn to match that left the
headline's almost entirely underneath its neighbour's — a region you could only
open by aiming at its edge. The driver asserts it from the rendered rectangles,
because it is the kind of thing that is obvious in a screenshot and invisible
in the source.

### One save, for the whole page

There were two, over two working copies, and **nothing on screen said which
covered what**: editing a place and pressing the Save at the foot of the page
stored nothing and reported success.

One button writes both endpoints now — `/api/kindle/config` then
`/api/kindle/slots` — and reports one outcome, in terms of the panel rather
than the server: *"Saved 6 readings and the appearance. The reader picks it up
on its next repaint."* A bar appears at the foot of the page as soon as
anything is unsaved and says what is in it (*"Unsaved: 2 settings, a place"*),
with **Discard** beside Save, which re-reads the device rather than reloading
the browser.

**Back to the built-in design** fills the form and waits. It used to write on
the spot; a destructive button that acts before the reader has seen what it did
is a button nobody can undo.

The rest of the page is the controls those rows point at:

| | |
|---|---|
| **Face** | Bookerly (default), Caecilia, Palatino, Baskerville, Helvetica, Futura, or a font-family list of your own. The FBInk panel gets it as `FONT_FACE` and draws in that face's files when the Kindle has them (`face_files()` in update_dash.sh: known names first, then any file named after the family), else in Bookerly; a custom list is Bookerly on the panel. `TRACE=1` logs the file it chose |
| **Clock** | plain, boxed, ruled, or with the date beneath |
| **Time** | `09:05`, `9:05`, `9:05am` |
| **Date** | `27 august`, `august 27`, `27.08.2026`, `2026-08-27` |
| **Pressure** | hPa, mmHg or inHg — the three-hour change follows it |
| **Temperature** | one decimal or whole degrees |
| **How often the reader reloads** | *Often*, *Balanced*, *Sparing*, or by hand — three named choices over the interval, whether it follows new data, and whether it pins to the minute, each saying what it costs. A cadence that matches none of them opens the fields by itself |
| **The reader** | the panel size for the FBInk script, and the outdoor and indoor sensors that feed the chart and the 24-hour history |
| **Readings** | what goes in each of the eleven places, and each one's caption, decimals, switches and grey level — inside the region that draws it |

The long explanations are still there and are folded into **“?”** disclosures:
every paragraph of them answers a question somebody actually asked, and all of
them at once was a page nobody scrolled to the end of.

The settings live in `config.kindle` (`src/core/Config.h`) and are read on
every render, so a save takes effect on the panel's next repaint. They survive
a reflash the way the rest of the configuration does, and they travel through
settings export and import.

### What is not settable, and why

Sizes, spacing, the greys, and the page width. The first three are what make
the page legible from across a room and were arrived at by measuring in a
browser rather than by taste; offering them would mostly offer a way to break
the page. The width stays `KINDLE_PAGE_W` because every size in the stylesheet
is derived from it at compile time.

### How it is emitted

The stylesheet in `KindleDashboard.cpp` is a flat, unconditional run of
`KD_S` / `KD_N` calls and stays that way; anything chosen is appended **after**
it as overrides, by `kdSkinCss()` in `src/web/KindleSkin.h`. Two reasons, and
the first is not cosmetic:

1. `tools/kindle_preview/preview.py` reconstructs the sheet by reading those
   calls out of the source. A branch in it would put every arm of every choice
   into the extracted CSS at once, and the preview would quietly stop being a
   picture of the page.
2. Reading the sheet against the design means reading it top to bottom.

A device on defaults emits an empty override block, which is also why the
defaults are the design rather than something more opinionated: nobody's page
changes appearance because the firmware learned it could.

### The clock styles keep the same height

Each of the four fits in the **100 px** the plain clock's line height sets for
that block, which is where the hairline under it falls and therefore where the
indoor row starts. Boxed takes its breathing room out of its own height, ruled
puts its border inside its padding, and the dated style takes 24 px from the
clock rather than adding them beneath it.

The figure used to be 139, from the layout where the clock sat BESIDE the indoor
block rather than above it and its height set where a divider fell. At 139 the
three non-plain styles came out over the 800 budget —
all three over, and none by enough to be obvious. The page now measures
**757–762 of the 800 in all four**, measured in a browser through `preview.py`,
which extracts the override arm from `KindleSkin.h` the same way it extracts the
base sheet.

### On the faces

Which of them a reader can actually reach depends on its firmware; every stack
ends in a generic family, so a face the device does not carry renders in the
browser's default rather than in nothing. The widest line the page can produce
is `-12° / 100%` in whole-degree mode, and it was checked against both a serif
and a sans fallback in a desktop browser — that is a check of the layout, not
of Bookerly, which is not installable here.

A custom family list is written straight into the page's stylesheet, so it is
filtered on the way in to letters, digits, spaces, commas, quotes and hyphens.

## When the panel repaints

Three ways, and one of them is not what it sounds like.

```ini
-DKINDLE_REFRESH_SEC=300       ; ceiling, and the fixed interval when following is off
-DKINDLE_REFRESH_MIN_SEC=60    ; floor: never repaint more often than this
-DKINDLE_DATA_PERIOD_SEC=60    ; how often readings are expected
-DKINDLE_FOLLOW_DATA=1         ; 0 for the old fixed interval
-DKINDLE_CLOCK_PIN_REFRESH=1   ; 0 lets the clock go stale between reloads
-DKINDLE_CLOCK_SYNC_GUARD_SEC=20 ; never reload sooner than this after rendering
```

### 1. The reader asks

A **refresh** button in the footer. A link, not a script, so a five-way pad
reaches it as readily as a fingertip.

It measures **78×27 CSS px**, which is about **12×4 mm** on any of the readers
this page targets — a 300 ppi Paperwhite scaling 600 CSS px across 1072 device
px and a 167 ppi Kindle 7 mapping them 1:1 both come to 0.15 mm per CSS px.

> An earlier version of this page claimed "128×46 device px, and 44 px is the
> smallest thing worth aiming at". That was wrong twice over: the 44 in the
> usual guidance is CSS px on a phone — roughly **9 mm** — and 4 mm is under
> half of it. The button is reachable with an infrared touch panel but it is not
> generous. Its type grew with the rest of the small end of the scale, which is
> where the height went: the page finishes at 778 of 800 and has none left over
> to make the box itself taller. Taking more would come out of the chart, which
> is a trade worth making deliberately rather than by accident.

> **Route order is load-bearing.** `AsyncCallbackWebHandler::canHandle` matches
> a URL that *starts with* its uri plus `/`, and the first registered handler
> that matches wins. `/kindle` registered before `/kindle/probe` and
> `/kindle/clear` swallowed both, and the sub-pages silently rendered the
> dashboard instead. The children are registered first.

### 2. The reader asks for a clean panel

E-ink keeps a ghost of what it drew before. A page of white and hairlines never
asks the controller for a full waveform, so a heavier layout can sit faintly
underneath for hours. **clear** walks `/kindle/clear` through four full-screen
frames, alternating black and white, and returns to the dashboard. That is what
actually resets the pixels; nothing an ordinary page draws will.

**forecast** asks the collector to fetch the forecast now instead of at the end
of its interval (`/kindle/forecast`), says so, and comes back to the dashboard
with the new one once the fetch is over. The page waits by reloading itself
every three seconds as `/kindle/forecast?w=<n>`, which asks for nothing and
only looks whether the fetch is still queued or running; it gives up after
45 s. The fetch itself runs on the collector's export task, never in the web
server, and is limited to one a minute whoever asks. The link is left out while
the collector is its own access point, and a collector with no station link
(access point, or its network down) queues nothing and says it is offline.

`?t=1` answers the same request in one plain line, for the panel's script and
the Modules page: `ok` (queued), `wait <s>` (fetched under a minute ago),
`off` (the module is off or has no location) or `offline` (no station link, so
nothing was queued). After `ok`, `?t=1&w=1` answers `pending` while the fetch
is queued or running and `done` once it is not, and asks for nothing itself;
`pending` in `/api/modules/forecast`'s status is the same flag.

The step number comes in a query string, so it is reader-supplied and clamped —
otherwise a stray link could build a chain that never comes back.

### 3. The page reloads itself — a timer, not a push

**The collector cannot make the reader repaint.** A browser redraws when it
loads a page, and it loads one only when it asks. Server-sent events or a socket
would need JavaScript the older firmware does not have, and holding a request
open on AsyncTCP until data arrives risks the one thing a device on a shelf must
not do.

So `KINDLE_FOLLOW_DATA` **predicts** instead. The page knows when the newest
reading landed and how often readings are expected, and aims its own reload just
after the next one is due:

| Age of the newest reading | Reload in |
|---|---|
| less than one period | just after the next is due (+4 s), clamped to the floor |
| one to two periods | the floor — late, but one missed post is ordinary |
| over two periods | the ceiling — the source looks down, and flashing will not fix it |
| no reading, or clock behind it | the ceiling |

That is the shape of the data path on its own. Read the next section before
relying on it: with the clock on the page it is not the binding constraint at
the default settings, and the panel follows the minute rather than the reading.

### …and the clock, which is usually the louder demand

The clock is rendered server-side. It is correct at the moment it is painted
and stale from then on, so **a clock showing minutes is a standing demand for a
repaint every minute** whatever the data is doing.

`KINDLE_CLOCK_PIN_REFRESH=1` (default) aims the reload at the next **minute
boundary**, and that is not cosmetic. A page that reloads at :58 of each minute
displays the previous minute for 58 seconds out of every 60 — a clock that is
wrong most of the time. Landing on :00 makes the displayed minute change when
the minute changes.

It is deliberately **not** a plain `min()` of the two demands, and getting that
wrong produced two bugs at opposite ends of the same minute:

- at **:58** the boundary is 2 s away, the sync guard pushes the clock's request
  past it, and a data path floored at 60 undercut it by two seconds — locking
  the page permanently to the :58 offset;
- requiring the data to be five seconds earlier fixed that end and broke the
  other: from **:41 to :54** the guard pushes the clock to 79…66 s, the data's
  60 clears the margin, and the alignment is stolen again.

So the test is not *&#34;is the data earlier&#34;* but *&#34;does the data genuinely need a
faster cadence than one repaint a minute&#34;*. Anything asking for 60 s or more
wants what the clock wants, and the clock's version lands on the boundary.

`tests/host/test_refresh_cadence.cpp` checks this exhaustively — from every one
of the 60 seconds in a minute, the next reload lands on a boundary — and runs in
CI under all three sanitiser modes. The second bug above was found by that test,
not by reading the code.

`KINDLE_CLOCK_SYNC_GUARD_SEC` (20 s) is what stops a nearly-arrived boundary
turning into a second flash moments after the page loaded; below it, the
following boundary is taken instead. It is separate from
`KINDLE_REFRESH_MIN_SEC`, which floors the **data** path only — the clock cannot
honour a 60 s floor *and* align from a cold load, so the first reload after a
fresh load may come in 20–79 s before the cadence settles.

**An unsynced device does not pin.** The page prints &#34;clock not set&#34; rather than
a time, so there is no clock to keep honest; pinning there would defeat the
backoff entirely and repaint every minute forever waiting on a node that is not
coming back.

**At the default settings the clock always wins.** The data floor is 60 s and
the clock never asks for more than 60, so `KINDLE_FOLLOW_DATA` changes nothing
unless pinning is off, or `KINDLE_REFRESH_MIN_SEC` drops below a minute with a
node posting faster than that. Said out loud because it would otherwise look
like the data logic is doing work it is not.

### The cost, plainly

Every reload repaints the whole panel: it flashes, and it draws battery. With
the clock pinned that is **about 1440 page loads a day** — a reader on a
charger, not one running a fortnight on its battery.

`KINDLE_CLOCK_PIN_REFRESH=0` lets the clock go stale by up to
`KINDLE_REFRESH_SEC` between reloads. For a 96 px clock read across a room that
is a confident lie, so prefer lowering `KINDLE_REFRESH_SEC` to something the
clock can live with over turning the pinning off.

## The other reader: FBInk, not the browser

Everything above is the page the Kindle's own browser loads. `kindle/` holds
the other reader — a shell script that fetches `/kindle/data`, a plain
`KEY="value"` payload, and draws it straight to the framebuffer with
[FBInk](https://github.com/NiLuJe/FBInk). No browser, no JavaScript, no
document to reflow: it exists because the 7th-generation Kindle's browser is
slow to wake and pushes a full-screen flash every time it repaints.

### Settings live on the device

The collector's address used to be a line in the middle of `update_dash.sh` —
the one setting that changes when a router hands out a new lease, and changing
it needed a text editor, a USB cable and a computer. It is `dash.conf` now,
beside the script, seeded from `dash.conf.default` on first run so that
reinstalling the extension cannot overwrite it.

A Kindle has no keyboard outside its own reader, so `settings.sh` is built
around not needing one:

- **Find collector** takes the Kindle's own IPv4 address, walks the /24 it sits
  on in parallel batches, and keeps the hosts that answer `/kindle/data` with a
  dashboard payload — the body is checked, because anything else on the network
  answering port 80 is not a collector.
- **Next collector** steps to the next address that scan found, wrapping round,
  which is the whole interaction when the first guess was wrong.
- The refresh **profiles** (fast, normal, battery saver, days) set the five
  intervals together, because "how often should the chart be redrawn" is not a
  question anyone wants to answer five times through a menu that can only step
  numbers. The **battery** modes and **quiet hours** are named choices for the
  same reason.
- **Info** prints what the device thinks is going on, which is the one page
  that used to need a USB cable — see [Settings → Info](#settings--info).
- And all of it is on the **tap menu's settings bar** as well, because the
  reader that needs a settings menu most is the one running with `GUI_STOP=1`,
  where there is no KUAL to open.

Values are validated where they are read, not only where they are written: an
interval of `0` would make the loop divide by it once a minute forever, so a
hand-edited `dash.conf` carrying one falls back to the default and says so.

### The refresh tiers

E-ink ghosts, and the cure — a flashing update, the panel driven to black and
back — is slow and visible. So it is spent where it buys the most:

| Every | Redrawn | Refresh |
|---|---|---|
| `CLOCK_EVERY` (1 min) | the clock | **flashing**, its rectangle only |
| `DATA_EVERY` (5 min) | the readings | plain, its rectangle |
| `GRAPH_EVERY` (15 min) | the chart | plain, its rectangle |
| `FORECAST_EVERY` (30 min) | forecast, week, footer | plain, its rectangle |
| `FULL_EVERY` (60 min) | everything | **flashing**, whole screen |

Inside the quiet hours nothing flashes and the clock tier stretches to
`QUIET_EVERY`; with `POWER=suspend` the wait spans every minute with no tier
due in it, rather than ending at the next minute boundary.

The clock changes every minute, so it ghosts first — and its rectangle is small
enough that flashing it is barely noticeable, which is why it gets hourly
treatment every minute while the rest of the screen waits.

`FORECAST_EVERY` is a *redraw* cadence and has nothing to do with how often the
forecast is fetched from the API: that is the collector's own interval
(`interval_min`, 10–360, in the Forecast settings). Setting the Kindle's
shorter just redraws the same numbers.

Two mechanics carry more of the result than the intervals do. Each tier
**clears its rectangle before drawing** — e-ink does not erase what it is drawn
over, so `21.0` replaced by `9.8` leaves the `0` standing. And each tier draws
with `fbink -b` (framebuffer only) and **refreshes once at the end**; without
it every string is its own visible repaint, twenty per page, each leaving a
ghost.

### The payload is data, and only some of it

`/kindle/data` arrives over plain HTTP as `KEY="value"` lines, and the reader
parses them rather than sourcing the file — sourcing it was executing the
forecast provider's free-text summary as root. But refusing to *execute* the
file is only half of it: the names it may *assign* have to be bounded too.
`PATH` is a plain variable name; so are `IFS`, `TMP`, `DASH_DIR` and
`SLEEP_PID`. A payload carrying `PATH=/mnt/us/evil` would have the next
`fbink`, `wget` or `date` call run an attacker's binary as root, and
`TMP=/mnt/us` would turn the cleanup handler's `rm -rf "$TMP"` into a wipe of
the user's documents when they pressed Stop.

So the parser takes an allowlist. `dash.conf` passes the exact key names it
owns; the payload passes `PAYLOAD`, which accepts the shapes the collector
actually emits — `Z_*`, `GRID_*`, `IN_ZONES`, `LBL_*`, `FC*`, `WK*`, `OUT_*`,
`IN_*`, `RES_W`, `RES_H`, the chart's axis (`CH_*`) and a handful of named
scalars (`CLOCK`, `CLOCK_ADVW`, `CLOCK_STYLE`, `DATE`, `TIME_FORMAT`,
`SHOW_CHART`, `SHOW_WEEK`, `CHART_OUT`, `CHART_IN`, `KEY_OUT_ADVW`, `LANG`,
`DECIMALS`, `SHOW_FLAGS`) — and drops everything else.

`RES_W` and `RES_H` get a second check, because they are interpolated into a
path that is then executed with `.` to load the layout: digits only, and a
plausible panel size, or the reader falls back to 600x800. Without it,
`RES_W=../../../../mnt/us/x` reached any `.conf`-suffixed file on the device.

### One design, two renderers — and what they were disagreeing about

The panel and the browser page at `/kindle` are the same design drawn twice,
from one set of settings, by two pieces of code that cannot see each other.
Every place they disagree is invisible from both sides: the reader switches
something off, the browser stops drawing it, and the panel on the wall — the
one anybody is actually looking at — carries on. Nothing errors.

Found by holding a photograph of the browser page next to a photograph of the
panel, which is the only instrument this had:

| | The page | The panel, before |
|---|---|---|
| The chart's numbers | five temperatures down the side, five hours along the bottom | **none** — a bare grid, which reads as a sensor that has stopped |
| An empty 24-hour record | a sentence saying it fills as readings arrive | the empty grid again, with no explanation |
| The chart's key | two swatches, at the weights of the lines they name | nothing at all — two lines and no way to tell which was which |
| Every caption | `text-transform:uppercase` | drawn as typed: `Навън`, `Mon`, `август` |
| The week strip | centred in each cell, numerals regular | left-aligned and bold, in all seven |
| The three outlook columns | centred on a `#f0f0f0` plate | left-aligned on white |
| A degree | `.unit-d`, 0.34em | 0.42em, the size of a spelt-out unit |
| The second headline value | `#444` — subordinate to the number it follows | full black, level with it |
| The hairline under the clock | `#d8d8d8` | `#aaa`, the weight of a section rule |
| A place set to "light" ink | `#aaa` | **nothing at all** — `kdInkFbink()` returned `GRAY10`, which is not a colour FBInk has, so the whole draw call failed silently |
| `KSHOW_CHART`, `KSHOW_WEEK`, `KSHOW_BIG`, `KSHOW_BATTERY` | section hidden | section drawn regardless |
| Twelve-hour clock, `9:05` without the leading zero, ISO dates | `kdFmtTime()` / `kdFmtDate()` | always `09:05`, always "27 august" |
| Boxed / ruled / dated clock | four styles in CSS | one, always |
| Hero, clock, forecast, footer, week numerals | 88 / 96 / 28 / 12 / 24 px | 84 / 88 / 26 / 11 / 22 |
| Every string, at the size both files agree on | the em is 88 px | **the em is ~76 px** — `px=88` is a line height to FBInk, not an em |
| Every gap computed from an advance | correct, the browser measures its own | a sixth too wide, so the headline's second value ran into the divider |
| Today, in the week strip | white on black | **a black rectangle with nothing in it**, then a white box with a black date in it — see below: asking FBInk for white on black is what draws the opposite |
| The forecast icon | an SVG chosen by a RANGE of WMO codes | a BMP named after the exact code — and there is no `fc_2` for partly cloudy, so: the question mark |
| The wind line | `вятър 5 km/h · 8 мин` | the wind alone; nothing said how old the forecast was |

### FBInk's `px` is a line height, not an em

The single reason the panel looked worse than the page rather than different
from it. FBInk sizes OpenType text with `stbtt_ScaleForPixelHeight(font, px)`,
and stb_truetype documents that as

    scale = pixels / (ascent - descent)

— its `px` is the whole span from the top of the ascender to the bottom of the
descender. CSS `font-size` is the em square, which for a text serif is some
14–20 % smaller than that span. So `px=88` and `font-size:88px` are **not the
same size**, `tools/check_kindle_parity.py` was right that both files said 88,
and the panel still drew every string about a sixth small: thinner stems, more
air between them, a screen made of correct numbers that looked cheap.

It also moved things. The panel places a value after another by adding
`size × advance-in-mille / 1000`, and the collector measures those advances in
thousandths of the **em** — so while the em was a sixth smaller than the size,
every one of those gaps was a sixth too wide. That is why the headline's
`/ 993 hPa` sat far from the temperature and ran into the divider.

`draw_text()` converts once, at the FBInk call, using `TEXT_PX_MILLE` from the
layout file — `(ascent - descent) / unitsPerEm` in thousandths. Past that
point one design pixel is one em pixel, which fixes the size and the
arithmetic together. The `.conf` keeps the design's number, so the parity
checker still compares like with like; the box is also started half its own
growth higher, so correcting the size does not drop every string down the
screen away from the coordinates it was tuned to.

That number is now read from the face itself. `font_setup()` opens the
regular and the bold file the panel draws with and reads what stb_truetype
reads — `hhea` ascender and descender over `head` unitsPerEm — into
`FONT_REG_SPAN`/`FONT_BOLD_SPAN` and their ascents. A single 1160 for every
face left any face with a taller span drawing that much smaller than the page,
the headline most visibly, and put its baseline where a different face's
would be. The layout's `TEXT_PX_MILLE` is only the fallback for a file that
cannot be read; `TRACE=1` logs the numbers each face gave.

Two things that were tuned against the old geometry moved with it, and are
derived now rather than written down: `baseline_mille` — where a baseline
falls below a design `top`, `0.800 × M − (M−1)/2` of the size, 848 at M=1.16
— and the week strip's two rows, which are centred in their cell from the
cell's height and the boxes' real heights. The layout still says how far
apart the two rows sit; where the pair sits is worked out, so it stays
centred whatever `TEXT_PX_MILLE` is. Left as they were, the day number sat
five pixels from the top of its cell and two from the bottom, on the one row
of seven identical boxes where three pixels of list is visible.

### The icon the panel is sent is already reduced

The page picks an SVG by a range — `code >= 61 && code <= 67` is rain. The
panel has eleven BMP files, one per range, named after the range's
representative, and no way in `sh` to reduce a code to its range. So it asked
for the code it was given: Open-Meteo answers **2** for partly cloudy about as
often as 1, there is no `fc_2_52.bmp`, and the fallback is `fc_-1` — the
circled question mark that is supposed to mean "no forecast at all". Three of
them across the outlook row, beside a browser page showing sun and cloud.

`weatherIconCode()` does the reduction, in the collector, and is what
`appendWeatherIcon()` switches on as well — so a range added there reaches both
renderers at once. `/kindle/data` carries `FC_ICON` and `FC0..2_ICON` beside
the raw `FC_CODE`, and the panel does no mapping at all. `check_kindle_parity.py`
holds every value that function can return to a BMP that exists.

### And each icon carries the ground it lands on

The page draws its glyphs as inline SVG with **no background at all** — stroke
work on a transparent canvas. So one drawing sits on the outlook column's
`#f0f0f0` wash and on the page's white beside the headline without being told
which, and the cloud body's `fill="#fff"` is doing a different job: it hides
the sun's rays passing behind the cloud.

FBInk cannot do that. It blits a rectangle of pixels, every one of them
opaque, so each BMP carries a ground of its own — and it was white for all of
them. The three outlook icons are dropped onto a `GRAYE` plate, so each came
out as **a white card inside the grey one**: three bright squares in the one
row of the panel meant to read as three quiet ones. The big icon beside the
headline lands on the page's white and was right all along, which is why this
was easy to look at for months without seeing it.

The outlook sizes — `FC_OL_SZ`, 34 px and 61 px — carry `GRAYE` as their
ground now; `FC_MAIN_SZ`, 52 px and 93 px, keep their white. Re-grounding one
is a **flood fill from its border**, never a global swap of one grey for
another: the enclosed whites are the knockouts, and flattening them into the
plate is what puts the sun's rays back through the cloud in front of them.

`check_kindle_icons.py` holds each file to the ground its size is drawn on,
and reads **both** grounds out of `update_dash.sh` — the pen the plate is
filled with and the pen the forecast zone is cleared with — rather than keeping a
copy. Repaint the plate in another grey and it fails there, not on the wall.

**The generator re-grounds through the same routine.**
`scripts/generate_kindle_icons.py` is what produces these files, and it filled
every canvas white: the twenty-two repaired by hand would have gone back to
white cards the next time anybody added a WMO code. It fills white and then
re-grounds the outlook size through `check_kindle_icons.reground()`, so what
it writes is what the checker checks, byte for byte. Its `RESOLUTIONS` comes
out of the layout files too — `FC_MAIN_SZ` and `FC_OL_SZ` are the panel's own
numbers, and the copy it used to keep was the one `check_kindle_parity.py`
read back to decide which BMPs must exist.

`--fix` re-grounds in place, and refuses to write when the flood fill escapes
into the artwork rather than leaving the file flattened. `--self-test` bends
every outlook icon five ways in memory — the ground swapped, the ground put
back and `reground()` held to its contract, a corner off, the fills flattened,
and that flattening with one white pixel left on the edge — and three ways for
the icon beside the headline, which has no plate to be flattened into.

**Each bend has to change a pixel, and the icon has to pass the plain check
first.** The first draft of that self-test, run against the white-grounded
icons, reported every bend caught while the plain check was failing all
twenty-two files: its fill was seeded from pixels that already held the ground
it wanted, so it mutated nothing and every bend was answered by the defect
that was already there.

### Reading what the panel actually drew

`TRACE=1` in `dash.conf` writes every FBInk call to `kual.log`, beside the
scripts, and draws nothing differently.

THE PANEL IS THE ONE RENDERER NOBODY CAN WATCH. The tests drive it against a
fake FBInk that records its argv; a browser page has a devtools pane; the
thing on the wall has neither. So a report that one cell "does not look right"
arrives as a photograph, and a photograph cannot tell a panel that drew the
wrong thing from one that drew the right thing and had it come out wrong —
which are different bugs with different fixes, in different files. One line
per call is the difference between reading and guessing.

A line per string, so it is off by default.

### White text on a plate is asked for by inverting, not by naming the pens

`-C WHITE -B BLACK` draws the **opposite** of what it says, and this took two
attempts and a photograph to see.

FBInk has a fast path in `print_ot()` for text whose two pens are pure black
and pure white:

    const short int layer_diff = (short int) (fgcolor - bgcolor);
    if (abs(layer_diff) == 0xFFu) {
            uint8_t ainv = 0xFFu;
            if (is_inverted) { ainv = 0U; }
            ...  pixel = lnPtr[k] ^ ainv;

It skips blending and uses stb_truetype's coverage mask directly, XORed with
`0xFF`. That XOR is the assumption that black-and-white text means BLACK ON
WHITE unless `--invert` says otherwise — so the empty ground around the glyphs
became white and the glyphs became black. On the panel: a white box with a
black date in it, in the middle of the black plate meant to contain a white
one. Asking for white on black is precisely the pair that triggers it.

So the two inverted places — today's cell in the week strip, and the boxed
clock — pass `-h`/`--invert` with the pens a NON-inverted call would use.
`--invert` flips the mask and the pens together, so white-on-black comes out
of both of FBInk's paths: the fast one, where the mask is used as-is, and the
general blend, where the pens are swapped before it runs.

It is also right on every Kindle. FBInk's own condition there reads

    (isKindleLegacy && !is_inverted) || (!isKindleLegacy && is_inverted)

— compensating for the legacy models' inverted colour map, so `--invert` means
the same thing to the eye on a K3 as on a KT2, and the panel needs to know
nothing about which it is running on.

`-O`/`--bgless` stays right everywhere else: over a tier's own cleared white
rectangle, it draws the glyphs and no box, so nothing rubs out what came
before it. It does not take the fast path at all.


### The tendency arrow is drawn, not typeset

The fonts a Kindle ships are book faces, and none of them has the arrows
U+2191…U+2198. FBInk draws a missing glyph as an empty box, so the pressure
tendency came out as a square on the panel while the browser page, which can
fall back to a system font, drew it fine. `draw_arrow()` in
`kindle/update_dash.sh` draws the five arrows the collector sends from
rectangles instead: a shaft and a head, on the baseline of the value beside
them, at the size the arrow would have been set in.

### Upper case, and why it has to be done at the collector

Every caption on this dashboard is set uppercase, and on the page that is one
line of CSS — which is why the string tables in `DashboardStrings.h` are lower
case and the note over `kdMonth()` says so. The panel has no CSS. It drew
whatever `/kindle/data` handed it, so one dashboard came out `НАВЪН` in the
browser and `Навън` on the panel, most visibly on the two strings a reader
typed themselves.

It cannot be fixed at the reader's end: `tr a-z A-Z` in busybox ash is
ASCII-only, so the panel would keep drawing `Навън` while uppercasing
`Pressure`. `kdUpperUtf8()` does it in the firmware, for ASCII and Cyrillic,
and copies through anything else untouched — a byte it does not understand is a
byte in a label somebody chose. Cyrillic straddles a UTF-8 lead-byte boundary
(а–п is `D0 B0..BF`, р–я is `D1 80..8F`), so the obvious single subtraction
turns "р" into a space and a capital; and a label too long for its buffer is
cut **between** characters, because half a two-byte sequence is not a shorter
word, it is a replacement glyph. `tests/host/test_dashboard_strings.cpp` holds
both.

### The chart's axis

The image is a 4-bit BMP and cannot carry text: drawing any would need a bitmap
font on the ESP32 that this firmware does not have. So the five values and the
five hours travel as strings in `/kindle/data` — with `CH_L`/`CH_R`/`CH_T`/`CH_B`
saying where the plot area sits **inside** the image, taken from
`ChartBmpCtx::init()` rather than re-derived at the other end — and the reader
places them with FBInk. The `lo`/`hi` they are computed from is the image's
own: the same 6 % padding with a 0.4° floor that `appendChart()` and
`ChartBmpCtx::init()` both apply, because a second opinion here would label the
image with somebody else's scale.

### Which two lines the chart draws

The desk page's chart has two lines — the solid one with its hourly low-to-high
band, and the dashed one — and the reader chooses what each follows, under
Settings → E-ink dashboard → Reader: `chart_a` and `chart_b` in
`/api/kindle/config`, `KindleConfig::chartA` and `chartB`. 0 is the chart as
it always was, the outdoor sensor's temperature and the indoor sensor's; 1..11
is a place (`hero`, `big`, `g1`..`g6`, `in1`..`in3`, in that order), and the
line follows whatever reading stands there; `chart_b` 255 is no second line.
A place with nothing in it draws the default, so emptying a place never
empties the chart. Still two lines and no more: each is a series in the trend
ring, and the chart's two come first in it (`kindleTrackTrends()`), ahead of
the places' own 24 h lines.

Two different metrics share no axis — a temperature and a pressure on one
scale are one flat line and one curve — so then the dashed line is drawn to a
scale of its own. Its values go down the right, in a margin as wide as the
left one (`ChartBmp::marginR(w, true)`, `kdPx(40)` on the page); the panel
gets them as `CH_Z0`..`CH_Z4` with their widths, always sent and empty when
the two lines share a scale. A pressure's values are in the unit the page
prints it in. The key under the chart names a chosen place by its caption, the
dashed one with "(right)" when it has its own scale.

### What keeps them together now

`tools/check_kindle_parity.py` reads the stylesheet out of the firmware — the
same extraction `tools/kindle_preview/preview.py` uses, so it cannot hold a
stale copy of the numbers — and asserts that every type size in it appears at
the right scale in both layout files, along with the three runtime clock
styles, the week strip's geometry and the chart image's own dimensions. It
checks **sizes and not positions**: the page is a flow layout and the panel is
absolute coordinates, so "where the forecast starts" is legitimately different
on each, and comparing those would be noise that trains people to ignore the
checker. CI runs it, and then breaks a number at each end to prove it notices.

**Where each is decided is the point of the fix.** A switch is applied on the
collector: `KSHOW_BIG` empties the place the way `KSHOW_GRID` already emptied
the grid, and the battery flag is folded into `OUT_BATT_WARN`, so a reader
running an older `update_dash.sh` gets the right answer too. What the panel
cannot be told in a value it already reads — the two section switches and
whether the chart has a line in it — arrives as one key each (`SHOW_CHART`,
`SHOW_WEEK`, `CHART_OUT`, `CHART_IN`) rather than as bits of `SHOW_FLAGS`,
because masking them in the script would put `KSHOW_CHART`'s numeric value in a
second file and the day it moves is the day the panel hides the wrong section.

The clock is the one that stays split, and deliberately. The **time** is the
Kindle's own — it redraws every minute, and the collector is fetched every few
at best — while the **format and the style** are settings, so `now_clock()` is
`kdFmtTime()` written in shell and the four styles are drawn with the
primitives a framebuffer has. Centring the boxed and ruled clocks needs a width
FBInk will not report, so the collector measures its own copy of the time and
sends `CLOCK_ADVW`, the same measurement every place already carries. It is a
sample rather than this minute's string: on the minutes where the two differ in
width — `9:59` to `10:00` on the lean clock — the centring is out by half a
digit until the next fetch, which beats the time set hard against the left edge
of a black plate.

`tests/kindle/drive_dash.sh` covers all of it, and CI takes the key back out
again to prove the suite notices.

### The tick aims at the minute

`sleep 60` in a loop is not a clock. A tick costs time — a fetch, a dozen
draws, a refresh — so each cycle takes 60+N seconds and the displayed minute
walks away from the real one, skipping a minute now and then to catch up. The
loop sleeps `60 - $(date +%S)` instead, which lands on the boundary however
long the work took. (Leading zeros are stripped first: `$((08))` is an error
in every POSIX shell, and `date +%S` produces one twice a minute.)

### It was speaking a language FBInk does not

Worth recording, because nothing in this repository could have caught it and
the symptom was not a crash. The renderer invoked `-p` for pixel coordinates
(it means `--padded`), `-M` for a partial refresh (`--halfway`, which centres
text vertically), `-R WxH` for a filled rectangle and `-L W` for a line —
neither exists, and `-L` is `--linecountcode` — `-F` with a font *path* when it
names a built-in font, and colours `GRAY10`/`GRAY14`/`GRAY15` when the palette
runs `GRAY1`..`GRAY9` then `GRAYA`..`GRAYE`. Text was positioned in character
cells while every layout file is written in pixels.

Since the script sends stderr to `/dev/null`, all of it failed quietly: the
chart and the icons drew, the text did not. `tests/kindle/drive_dash.sh` now
runs the drawing code against a fake `fbink` that records its argv and
validates every call against FBInk's own option table — the only way any of
this can be checked without a Kindle on the desk. It also walks a simulated
hour of the tier schedule, and asserts the four rectangles tile both shipped
panel sizes, since a gap between two of them is a strip nothing ever repaints.

## The 24-hour trend needs its own storage

This is the part worth understanding before you wonder why a new feature
appeared alongside the page.

`webRingBuf` holds a **fixed byte budget** of raw readings — about 227 entries
on a C3. A build emitting ~19 metrics every 10 s fills that in roughly **two
minutes**. Even the 4 MB PSRAM ring on an S3 reaches about eight hours, and
the FS-backed history that would cover the rest is still stubbed out.

So a 24-hour trend cannot be a query over existing storage. `TrendRing` keeps
a fixed grid of hourly aggregates instead:

```
4 series × 24 hours × 12 bytes ≈ 1.2 KB of RAM, constant
```

That is affordable on every target including the C3, which is what makes the
headline feature work on the board you probably have rather than only on the
one with PSRAM.

**Which four is the reader's choice, not a fifth series.** `kindleTrackTrends()`
keeps, while there is room: the desk chart's two lines (`chart_a`,
`chart_b`; by default the outdoor and indoor temperatures), then the outdoor
temperature and the headline's own reading, then in place order every place
ticked *24 h line* or showing a pressure tendency arrow, then the outdoor
pressure and humidity. With both pages on the wall, upright, no desk chart
can be shown, and its two lines go after the places instead. A places save applies it at once
(`TrendRing::keepOnly()`): a series no longer chosen is dropped with its
hours, a new one starts empty and fills an hour at a time, and the ones that
stay keep their history.

It stores **min / max / mean per hour**, not raw samples. A 6" panel cannot
resolve more than a couple of hundred horizontal pixels of line anyway, and
min/max is what makes an overnight frost visible — a mean-only trend hides
exactly the excursion you want to see.

Hours with no reading **break the line** rather than interpolating across the
gap. A flat line through a four-hour outage reads as "it was steady", which is
a lie the chart should not tell.

Vertical rules every three hours give the eye something to count against. The
hour labels are six-hourly — closer together they crowd — so between two of
them there was nothing to carry a point on the curve down to. They are drawn
first, so the band and the lines cover them, and lighter than the horizontals
because they are scaffolding rather than data. `#d5d5d5` rather than something
fainter: the panel quantises to 16 levels and a near-white rule rounds away to
nothing.

The grid fills as readings arrive, and it **survives a restart of the
collector**. `TrendStore` writes a CRC-checked snapshot of the ring to
`/trend.bin` on LittleFS whenever an hour rolls over — not on every reading —
via `/trend.tmp` and a rename, so a power cut during the write cannot leave a
half-file. On boot the snapshot is **merged by name** into the series that have
already been registered: it can claim a track that exists and nothing else, so
a saved file cannot invent a series or squat on a slot that now belongs to a
different sensor. A bad magic, a bad version, a wrong length or a single
flipped bit anywhere in it is refused and the live ring is left untouched.

Expect a partial chart only on the first run of a new collector, and after a
gap longer than the window; the section says so rather than drawing an empty
box.

## Forecast

Weather&Radar (WetterOnline) has **no publicly documented free API** — it is a
B2B product behind a commercial agreement. Two providers that do publish one
are implemented:

| Provider | `provider` | Key | Notes |
|---|---|---|---|
| Open-Meteo | `open-meteo` | none | No account, no quota worth counting. The default. Plain HTTP on the ESP32-C3, where a TLS session does not fit the heap (`-DFORECAST_OPENMETEO_TLS=1` restores HTTPS); HTTPS elsewhere. |
| OpenWeatherMap | `owm` | required | Free tier ~1000 calls/day. Always HTTPS, because the URL carries the key. |

Configure via the module UI or `modules.json`:

```json
{
  "forecast": {
    "enabled": true,
    "provider": "open-meteo",
    "outlook": "hourly",
    "lat": 42.6977,
    "lon": 23.3219,
    "interval_min": 30
  }
}
```

### The three outlook columns

`outlook` chooses what the right-hand side of the forecast row steps through:

| Value | Columns | Shows |
|---|---|---|
| `hourly` (default) | +3 h, +6 h, +9 h | temperature at that hour |
| `daily` | tomorrow, +2, +3 days | that day's high / low |

An hour has no range to report, so hourly columns print one figure — printing
`11° / 11°` would imply a precision the slot does not have.

**Open-Meteo** serves both from one request. `forecast_hours` anchors the
hourly array on the current hour rather than local midnight, which is what
makes indices 3/6/9 mean +3/+6/+9 h without any date arithmetic on the device.

**OpenWeatherMap's free tier does not have a daily endpoint**, and splits what
Open-Meteo returns in one response across two: `/weather` for current
conditions, `/forecast` for the 3-hourly list. So the OWM path makes two
requests back to back — together about 12 s worst case against ExportTask's 30 s
watchdog, which is why the per-request timeout is 6 s and redirect following is
off.

In `daily` mode the OWM days are **aggregated from that same 3-hourly list**:
high and low per local day, with the condition taken from the slot nearest
midday. Nearest-midday rather than first-of-day on purpose — an early-hours
shower should not make an otherwise sunny day render as rain. `cnt=24` bounds
how much JSON lands in heap.

If the outlook request fails the current conditions are still shown: three
empty columns are a smaller loss than a blank forecast block.

`interval_min` is clamped to 10–360. A forecast does not change faster than
that, and the floor is what keeps a misconfigured device off a provider's
rate limit.

### The temperature on the dashboard is yours, not the forecast's

Deliberately. The headline figures are what your BME280s measured; the
forecast contributes only the sky. A forecast's "current temperature" is an
interpolation from a station that may be 20 km away, and putting it beside a
real reading invites trusting the wrong one.

### A stale forecast is kept, not blanked

A failed fetch does not invalidate the cache. A three-hour-old forecast is
still broadly right, and blanking the panel because one HTTPS request timed
out trades useful for nothing. The age is printed, so you can judge.

### The page a collector with no forecast draws

**A collector running as its own access point cannot fetch one at all.** Wifi
and ESP-NOW nodes talk straight to it, nothing is upstream, and the forecast
band is 124 px of the 800 px panel — an eighth of the page that can never be
filled. Until this it stayed there: white space with a rule over it on the
panel, and a circled question mark in the browser, because the section was
settled at build time and not at render time.

The standalone page takes the band out and gives it to the readings.

|  | ordinary | standalone |
|---|---|---|
| top block | 20…282 | **20…406** |
| chart | 308…528 | 432…652, the same size |
| forecast | 552…676 | — |
| week strip, footer | 676…800 | unchanged |

**The type grows by a sixth, not a third.** The freed band is vertical and the
columns are the width they always were, so every number is limited by the cell
it sits in rather than by the room above it: "1008 hPa" three across is 87 px
of a 90 px cell at 31, "21.4°" is 110 of the indoor row's first 111 at 56, and
"17:40" is 260 of the clock's 264 at 110. A size a third larger overruns on the
day the pressure goes to four digits — which is every day — and neither
renderer wraps: the browser clips and FBInk draws straight over its neighbour.
What is left over becomes air around the numbers, which a panel read from
across a room wants anyway. `tests/web/drive_kindle_page.py` measures the
widest string each reading can produce against its column, so the next person
to enlarge one finds out here rather than on the wall.

**Who decides.** The collector: it is the only end that can see whether a
forecast is coming, and it says so in every payload as `PAGE_MODE`. It draws
the standalone page while `apModeTriggered` is set, while the build has no
forecast module, or while nothing has refreshed the forecast for six hours —
the last because a collector that keeps wifi but loses its upstream serves a
forecast that is still formatted, still plausible, and hours stale.
`config.kindle.layoutMode` (the settings page's **The page's shape**) fixes it
either way, and `LAYOUT=` in `dash.conf` — or KUAL's **Settings → Screen →
Page shape** — lets the reader overrule the collector.

**How the panel carries two layouts.** `kindle/layout/600x800-standalone.conf`
is an OVERLAY, sourced on top of the panel's own layout and carrying only the
numbers that move, so the base file stays the one description of the panel. A
panel with no overlay of its own keeps the ordinary page, band and all —
`fc_wanted()` reads the layout that actually LOADED rather than the one that
was asked for, because hiding the block on coordinates that still have a band
for it is the 124 px hole this exists to close. A page that changes shape while
running asks for a full repaint: the tiers repaint their own rectangles only,
so without it the old chart would sit beside the new one for up to an hour.

`RULE3_Y` is not only a rule. `zones_derive()` cuts the refresh rectangles at
it, so on the standalone page it is set to the week heading's own rule: the
chart's rectangle reaches it, and the one below is exactly the week strip and
the footer — which is what they were under the forecast all along. Nothing
draws a line there, because a second hairline one pixel above the week's would
be a two-pixel line nobody asked for.

**Both renderers now work it out rather than read it.** With a collector
that sends a layout, the standalone page is simply the layout with no forecast
band — see [The layout follows what is on the page](#the-layout-follows-what-is-on-the-page).
The overlay file and the `.sa` rules remain what a panel on an older collector
draws, and the parity checker still holds them together.

**And the footer says where you are.** "Measured on site" is the right thing to
say about numbers that came over a network from a windowsill; on an access
point with nothing upstream the useful sentence is which network this is and
whether anything is still reporting into it — `AP ESP32-Logger · 3 nodes ·
2 min ago`, built from `NodeTable`'s own record of what it has heard.

### On OpenWeatherMap's high/low

On the free current-weather endpoint, `temp_min`/`temp_max` are the spread
across nearby stations **at this moment**, not today's high and low. They are
shown as-is rather than relabelled — inventing a daily range the API did not
supply would be worse than a narrow one. Open-Meteo's daily fields are the
real thing, which is one more reason it is the default.

## Week strip

The foot of the page carries the current week with today inverted, under a
month heading set like the two section headings above it. It answers the
question a static panel on a shelf is otherwise bad at: what day is it.

The day numbers alone say which day but not which month, which is what the
masthead used to answer. A week can straddle two months, and then one name is
wrong about half the row, so both are named — `НОЕМВРИ – ДЕКЕМВРИ`. They are
read off Monday and Sunday rather than off today, because today may be either
side of the boundary.

Monday-first. `tm_wday` counts from Sunday, so the column index is
`(wday + 6) % 7`; getting that backwards misplaces today on Sundays only,
which is the sort of bug that survives a casual look. The days either side are
walked on the epoch rather than on `tm_mday`, so month and year ends are
correct for free.

Today is marked by inverting the cell rather than outlining it: a filled block
is the one mark that stays unambiguous after e-ink dithering, where a thin
ring can read as a smudge.

## What a dashboard costs the Kindle

The i.MX6SL never reaches a hardware suspend while `update_dash.sh` is
looping, and the radio stays associated whether or not anything is being
fetched:

| | |
|---|---:|
| CPU awake in a shell loop | ~25–35 mA |
| WiFi associated, idle (beacons, DTIM, the radio) | ~30–50 mA |
| Amazon's reader framework in the background | ~10–15 mA of the CPU's share |

That is 60–80 mA against a cell that left the factory at 890–1420 mAh and, ten
years on, is likely 600–900. A day and a half, on a panel that hangs on a wall
with no cable.

**Most minutes need none of it.** The clock is drawn from the reader's own
clock — `CLOCK_EVERY=1` costs one e-ink update and no network at all — and the
tiers already say which minutes do: `DATA_EVERY=5`, `GRAPH_EVERY=15`,
`FORECAST_EVERY=30`. Four minutes in five, the radio is paying for nothing.

`POWER` in `dash.conf` is three settings, each a superset of the one before,
because each asks for more trust that a ten-year-old device comes back:

| | | |
|---|---|---:|
| `awake` | what this always did; nothing is touched | 1–2 days |
| `wifi` | the radio is off except around a fetch | ~3 days |
| `suspend` | the above, and the wait between ticks is a real suspend to RAM with an RTC alarm | see below |

**`suspend` on its own does not buy days, and the menu entry that set it said
it did.** With `CLOCK_EVERY=1` the panel suspends and comes back *sixty times
an hour* — and each of those is a resume, a draw, and a flashing refresh of the
clock rectangle: 1440 of each a day, for a setting whose whole promise is that
the reader stops doing things.

The saving is in not waking up. Two changes make it real:

- **the wait spans the empty minutes.** `minute_busy()` asks the tiers whether
  a given minute has anything in it and `next_due_in()` walks forward to the
  first one that does, so the RTC alarm is set for *that* minute rather than
  for the next. At the battery-saver intervals fourteen minutes in fifteen have
  nothing due, and the panel was waking for every one of them to find that out.
  Capped at `SLEEP_MAX_MIN` (30) because a panel should come back and look at
  itself now and again whatever the intervals say — a fetch that has been
  failing for half an hour is worth finding out about;
- **the clock is what decides how long that is**, so the mode that promises
  days has to slow it down. KUAL → Settings → Battery → **deep sleep, rare
  updates** (`settings.sh power days`) sets `POWER=suspend` *and* clock 15 /
  data 30 / chart 60 / forecast 60 / full 240 in one write. Quiet hours do the
  same thing for the night alone.

**And `rtc0` was a guess.** A reader with more than one RTC — the SoC's and the
power chip's — does not promise that the first one holds the alarm the kernel
will honour, and on the reader where it does not, `suspend_for()` correctly
refuses to go down (the alarm does not read back) and the deep sleep simply
never happens, with nothing anywhere saying why. `rtc_pick()` writes a probe
alarm to `rtc0`…`rtc3`, reads each back, takes the first that sticks, enables
its `power/wakeup` where that node exists, and logs which it chose.
`Settings → Info` prints it — and because that screen runs the same probe,
whatever alarm a node already held is read first and written back afterwards:
looking at a status page must not cancel powerd's own wake.

`wifi` cannot fail in a way the panel does not already handle: a fetch that
finds no network keeps the last reading on screen, which is what it does when
the collector is down. Association is not instant — four to ten seconds for
the chip and DHCP — so `net_up()` waits for `cmState` to say CONNECTED rather
than sleeping a fixed guess, and gives up after `WIFI_WAIT` and tries the
fetch anyway: a wrong answer from a daemon is not a reason to skip a request
that might work.

**`suspend` is the one that can end the dashboard rather than degrade it.**
Everything else here recovers by itself; a suspend with no alarm behind it is
a panel that stays dark until somebody presses the power button. So
`suspend_for()` clears the alarm, writes it, **reads it back**, and refuses to
go down unless the value stuck — and `nap_to_minute()` treats that refusal as
the ordinary path, falling back to a plain sleep **of the minute it was going
to wait anyway**, not of the half hour the suspend was going to spend down: the
long wait is bought by the machine being off, and a reader that cannot suspend
would otherwise sit awake and unresponsive through it. Every exit from
`suspend_for()` that is not a completed sleep takes the alarm back off the RTC,
so nothing is left pending to pull the reader out of powerd's own sleep later.
`RTC_WAKEALARM` and
`PM_STATE` are variables so the tests can point them at a temp file; a test
that wrote the real `/sys/power/state` would suspend the machine running it.

`GUI_STOP=1` stops Amazon's reader framework — `stop lab126_gui`, or
`killall -STOP cvm` where that service is not there. **Stopped, not killed**: a
stopped job comes back with `start` and a SIGSTOPped VM with SIGCONT, where a
killed `cvm` needs a reboot. Off by default, because it is the setting that
makes the device stop being a reader.

**And it is the one setting KUAL cannot undo.** KUAL is a Kindlet, hosted by
the framework this switches off, so "press Stop in KUAL" — the way back from
everything else here — is not on the screen while it is on. An earlier version
of this page said it was. The ways back are:

- set `GUI_STOP=0` in `dash.conf` over USB. `gui_apply()` re-reads and
  re-applies it every minute, exactly like every other key in `conf_keys()` —
  it used to be read every minute and applied only at startup, which made
  turning it on from Settings do nothing and turning it off do nothing until
  Stop;
- run `stop.sh`, which restores the framework itself rather than relying on the
  dashboard's exit trap;
- hold the power button until the reader reboots, which clears both forms.

**On some firmware the framework also serves the radio.** `com.lab126.cmd` is
what `net_up()` and `net_down()` talk to, and where it shares an upstart job
with the reader, `GUI_STOP=1` plus `POWER=wifi` would turn the radio off and
never get it back — every fetch failing for the rest of the run with nothing on
the panel to say why. `net_up()` is the only place that can tell the two
firmwares apart, because it is the only one that asks: if the radio cannot be
set while the framework is stopped, the framework goes back, the radio is asked
again, and `GUI_STOP` stays off for as long as anything needs the network. Ten
milliamps is worth less than a dashboard that updates.

**Stop hands the device back.** `cleanup()` restores the framework first and
then the radio — that order, because the framework is what answers for the
radio on the firmware above — and only restores a radio this script turned off,
which is not the same question as what `POWER` says by the time Stop is
pressed. Switching `POWER` back to `awake` mid-run used to strand the radio:
`awake` is the value that makes every path return without touching anything,
Stop included, so undoing the setting left the reader with no network and
nothing that would restore it. `power_apply()` is what closes that.

**And when nothing runs the trap at all.** `stop.sh` sends SIGKILL ten seconds
after SIGTERM, so the dashboards whose `cleanup()` never runs are exactly the
ones it creates — along with the wedged, the OOM-killed and the killed by hand.
The dashboard writes what it took into `radio-off` and `gui-stopped` under its
own temp directory, and `stop.sh` reads those and puts back precisely that:
a reader on `POWER=awake` who never turned `GUI_STOP` on does not get their
radio switched on by a script they asked to stop.

## The screen the panel is drawn on

**FBInk writes to the framebuffer. It does not own the screen.** The reader's
own framework does, and that is the whole of two complaints that look like
separate faults:

- **the dashboard drops back to the home screen and takes a minute to come
  back.** The framework repainted its library over us — a cover thumbnail
  finishing, the status bar ticking, a sync — and nothing redrew until the next
  tick came round;
- **tapping the dashboard opens a book.** The touch never reached this script.
  It went to whatever the framework was showing underneath.

`CANVAS=blank` asks the framework to put its chrome away
(`com.lab126.pillow disableEnablePillow`). It is half the fix and costs
nothing: the status bar and the toolbars are the parts that repaint most often.
The whole fix is `GUI_STOP=1`, which stops the framework altogether — and the
tap menu below is what makes that safe to use, because it is the way back that
stopping the launcher otherwise takes away.

### The tap menu

**A bar that is not there until you ask for it.** The dashboard is a picture
with no controls on it, which is right for something read from across a room
and wrong the moment somebody is standing in front of it wanting it refreshed.

Tap once and a bar appears along the bottom ninth of the screen, ruled into one
slot per button: **Refresh · Awake/Sleep · Forecast · More · Exit**. Tap a slot and it runs; tap
anywhere above the bar and it goes away. A bar left up on its own is dismissed
at the next tick rather than drawn through, because a zone repainted over half
a bar is a smear nobody asked for.

**`MENU_ACT` is the list that decides what the bar is** — how many buttons it
has and what each one does — out of six words:

| | |
|---|---|
| `refresh` | fetch everything and redraw the whole page now |
| `forecast` | ask the collector for a fresh forecast (`/kindle/forecast?t=1`), say on the bar what it answered, and redraw the page once the collector says the fetch is over (`?t=1&w=1` every 3 s, 45 s at most). The collector allows one fetch a minute; inside that the bar says how long to wait, and a collector with no network says it is offline |
| `wake` | stop sleeping, so the device can be told things; pressed again, go back to sleeping. It writes `POWER` to `dash.conf`, so KUAL and the panel agree about it afterwards |
| `settings` | a second bar: **Find · Next · Battery · Info · Back** |
| `hide` | put the bar away, which tapping above it also does |
| `quit` | end the dashboard, after asking |

**`MENU_LBL` only names them**, in whatever language, in the same order. The
`wake` button is a toggle, so its label may carry both directions separated by
a slash — `Awake/Sleep` — and the bar draws the half naming where the next tap
goes: a button reading "Awake" that sends an already-awake panel to sleep lies
about itself, on a screen that gives no other feedback at all.

**The labels are taken only when they are demonstrably yours**: as many of them
as there are buttons, and not the four the package ships. Anything else is
labelled from the actions themselves — `refresh` draws *Refresh*, `hide` draws
*Hide* — because a bar whose words are one place along from its buttons does
not merely fail to help, it says the wrong thing about what a tap will do.
Every `dash.conf` written before `MENU_ACT` existed carries exactly three
labels for a bar that now has four buttons, and changing `MENU_ACT` while
leaving `MENU_LBL` alone leaves four shipped words over four buttons that are
no longer the ones they name. Change both together, or leave `MENU_LBL` out and
let the actions name themselves.

**The type shrinks to fit the slot it names.** FBInk will not report how wide
it drew a string and `${#var}` counts bytes, so `str_chars()` counts
*characters* instead — every UTF-8 character has one lead byte and its
continuations are `0x80`–`0xBF`, so dropping the continuations and counting
what is left works in any language — and a proportional serif at half its size
per character bounds the size for all of them. Five buttons on a 600 px panel
is 120 px each, and "Settings" at the height this bar used to ask for is 130 of
them.

**Exit asks first.** One tap turns the whole bar into the confirmation — one
button, full width, so the second tap cannot miss it and nothing else on the
bar can be hit by accident while it is up. This panel's touch calibration is
the thing most likely to be wrong on any given reader, and Exit is the one
button where being wrong cannot be undone from the sofa. Anything else cancels.

**Exit runs the same `cleanup()` Stop does** — the radio back, the framework
back, the chrome back. That is deliberate: it is the recovery path `GUI_STOP`
removes along with KUAL. So is the settings bar: with the framework stopped
there is no KUAL to change a setting from, and **Find**, **Next**, **Battery**
and **Info** run the same `settings.sh` the menu entries run, drawn where a
finger can reach them.

| | |
|---|---|
| `TOUCH` | 1 to arm the menu — **on by default now**: it is the way back from `GUI_STOP`, and a setting whose job is to be the recovery path has to be there before anybody needs it |
| `WAKE_MENU` | 1 for the power button to open it after a suspend |
| `WAKE_HOLD` | seconds to stay awake and listening after such a press |
| `TOUCH_DEV` | the input device, or empty to find it |
| `TOUCH_MAXX`, `TOUCH_MAXY` | the panel's full scale, or 0 where it already reports screen pixels |
| `TOUCH_SWAP` | 1 for a panel that reports Y where X is expected |
| `MENU_ACT` | what the buttons do, separated by bars |
| `MENU_LBL`, `MENU_LBL2`, `SURE_LBL` | the labels for the two bars and the confirmation |

**How the touch is read.** An input event is sixteen bytes — two 32-bit
timestamps, a 16-bit type, a 16-bit code, a 32-bit value — so one
`dd bs=16 count=1` is exactly one event and `od -tu2` prints it as eight
numbers. busybox has both; it does not have `evtest`. The touchscreen is found
as the input device that reports **absolute** positions, because the power
button and the cover magnet report keys and nothing else.

> **One `dd` per event, not `od` across the stream.** The first version piped
> the whole device through a single `od`, which block-buffers when its stdout
> is a pipe: a tap produced nothing at all until four kilobytes of output had
> piled up — about a hundred events — and then arrived as a burst. Measured,
> not guessed. The menu would never have opened. The device is silent until a
> finger lands, so a fork per event is a fork per touch and nothing at all
> while nobody is touching.

A stroke is **one** tap however many positions it reports. What ends a contact
is the finger leaving, which panels say in one of two ways — `BTN_TOUCH` going
to zero, or a frame carrying no coordinates at all — and both are honoured,
because which one a reader speaks is the reader's business. Only `SYN_REPORT`
ends a frame: `SYN_MT_REPORT` separates the contacts inside one, and
`SYN_DROPPED` is the kernel saying its queue overflowed and the state is not to
be trusted.

> **A frame counter was the first answer and the wrong one.** Forty frames were
> dropped after each emit, but a real tap is three to thirty — so the budget
> left over from one tap swallowed the next, which is to say the tap that opens
> the bar ate the tap that presses the button it opened.

**The labels are the script's own, not the collector's.** The moment this bar
is most wanted is the one where the collector cannot be reached, so a menu
whose words arrive over the network is a menu that is blank exactly when it
matters. They are left-aligned in their thirds with the thirds ruled, because
FBInk will not report how wide it drew a string and `${#var}` counts bytes —
`Обнови` is twelve of them for six letters — so a centred label would be
centred on a measurement that is wrong for half the languages this panel
speaks.

**Calibration, if a reader needs it.** Several Kindles report screen pixels and
need nothing. Where one does not, run with `TRACE=1` and tap the corners: the
log prints every touch raw and mapped, which is where `TOUCH_MAXX` and
`TOUCH_MAXY` come from.

**What it costs while it is on:** one background process blocked in `read(2)`,
and the wait between ticks becomes a read on a FIFO — sliced into two-second
reads so a signal is still noticed promptly, since `nap` being a killable
background sleep is what made Stop feel immediate. The slices are bounded by
the **clock**, not by counting them: `read -t` is not POSIX, and a shell
without it errors at once rather than waiting, which would turn a minute's wait
into thirty instant iterations and the main loop into a spin — fetching and
flashing the panel as fast as the CPU allows, on a battery.

### Waking it up

**A suspended Kindle wakes from the power button. It does not wake from the
touchscreen** — the touch controller has no power while the CPU is down, which
is the same reason a sleeping Kindle does not wake when you touch its screen.
So the button is the way in, and for a long time the panel did not notice it
had been used: `echo mem` returned, the loop ran an ordinary tick, four minutes
in five nothing was due, nothing was drawn, and the reader went straight back
down. The press worked perfectly and was indistinguishable from a dead button.

**A write to `/sys/power/state` that returns without suspending is the one
failure this could have made worse than the bug it fixes.** The early-wake path
below answers a resume by repainting the whole page and putting the bar up; a
write that comes straight back would do that on every pass through the main
loop — a flashing panel and a battery emptied in an afternoon, rather than a
panel that merely never sleeps. So `suspend_for()` times the write against
**both clocks — the RTC's `since_epoch` and the system's — and believes
whichever of them ran**: the system clock is not guaranteed to be advanced
across a suspend, and asking it alone called a perfectly good fifteen-minute
sleep "no time passed" on a reader whose clock resumes where it left off,
turning `POWER=suspend` into an ordinary sleep for the rest of the run. It
calls anything under `SUSPEND_MIN_DOWN` (2 s) on both *not a suspend*:
it returns non-zero, the caller sleeps the ordinary way, and the reason is
logged **once** rather than once a minute, because `/tmp` is a ramdisk on a
device that runs for months. A person pressing the button within two seconds of
it going down loses that press and presses again; a reader that cannot suspend
at all loses nothing.

**Nothing has to identify the wake source to fix that.** The alarm says when we
meant to come back and the RTC says when we did: a resume with more than
`SUSPEND_SLACK` (3 s) of the wait still to run is a resume nothing scheduled,
which on this device is a person — the power button, or a cable. `suspend_for()`
sets `SUSPEND_EARLY`, and `nap_to_minute()` answers it with `wake_interactive()`:

1. the window opens for `WAKE_HOLD` seconds (120 by default), and every tap
   pushes it out again;
2. `prevent_sleep` is re-applied, because powerd re-arms its own screensaver
   across a suspend on some firmware — the one call that has to be made again
   rather than once at startup;
3. the touchscreen is armed **even when `TOUCH=0`**;
4. the whole page is repainted — the framework may have put its screensaver on
   the screen while the CPU was down, and no tier would have cleared it for up
   to an hour — and the bar goes on top of it.

`nap_to_minute()` then sets `WOKE_UP`, and the main loop's first act is to go
straight back to listening for a tap. That flag is not a detail: the loop
cannot otherwise tell a wake from a wait that ran out, and what it does with
one of those is dismiss the bar and repaint — so the bar was erased within
milliseconds of being drawn and the button still looked dead, with the panel
flashing twice on the way. `tests/kindle/drive_dash.sh` fails if the flag or
the loop's answer to it goes.

When the window runs out the touchscreen is disarmed and the panel sleeps
again. Nothing has to be remembered or undone.

**`TOUCH=0` with `WAKE_MENU=1` is the combination worth having on a wall:**
nothing reads the panel while nobody is there, and the button summons a menu
when somebody is. With `TOUCH=1` the bar is always available and a tap opens
the same window, so a reader working through the settings bar does not have the
panel suspend under them.

**What stops a suspend is somebody being there, not the menu being armed.** It
used to be the other way round — `nap_to_minute()` refused to suspend while the
tap reader was running — which quietly made `TOUCH=1` cancel `POWER=suspend`
altogether: the two settings a reader most wants together were the one pair
that could not be had. `tests/kindle/drive_dash.sh` fails if that gate comes
back.

**Pressing the power button while the panel is `awake` is a different thing.**
powerd handles it and sends the reader to sleep by the firmware's own path, and
it comes back with Amazon's screensaver on the screen. Nothing here would have
repainted until a tier came round. `lost_time()` notices instead: a wait that
took far more than the `LOST_MIN` (25 s) it asked for means the reader was
asleep, and the page is redrawn. That covers a framework repaint and a stepped
clock as well, and it needs to know nothing about which of them happened.

**Nothing falls through to Exit.** `outside` is the default and every way out
of the hit test leads to it, so a coordinate that is out of range or not a
number — an uncalibrated panel reporting thousands on a 600×800 screen, which
is the exact case `TOUCH_MAXX` exists for — dismisses the bar. It used to
select the right-hand third, so the reader's second tap exited the dashboard.

`TOUCH_MAXX` and `TOUCH_MAXY` name the ranges of the values the panel reports
**first and second**, which is what the `TRACE` line shows — so on a swapped
panel they move to the other side with the values. Dividing a swapped reading
by the other axis's maximum is how a calibrated panel still lands on the wrong
third.

All of it is reachable from KUAL under **Settings → Screen**.

## Quiet hours

A flashing refresh is a black frame, and at three in the morning in a bedroom
it is the brightest thing in the room. It is also the most expensive thing this
panel does, on the hours when nobody is reading it.

Between `QUIET_FROM` and `QUIET_TO` — hours, 0–23, wrapping round midnight,
equal to switch it off — nothing flashes and the clock is drawn every
`QUIET_EVERY` minutes instead of `CLOCK_EVERY`. With `POWER=suspend` that is
what turns the night into one long sleep rather than sixty short ones, because
the clock is the tier that decides how long a suspend can be.

The morning is paid for in one go: **leaving the quiet hours spends a whole
flashing refresh**, which is where a night of partial updates goes. That is the
one moment when clearing it costs nothing anybody is awake to mind.

`quiet_now()` is asked by four things a tick and `date +%H` is a fork, so it is
evaluated once into `QUIET_IS` and read from there.

KUAL → Settings → **Quiet hours**, or `settings.sh quiet night|off|FROM TO`.

## The footer says what the panel knows about itself

**The battery badge on this page belongs to the outdoor node.** The reader's
own battery — the one that decides whether the panel is still on the wall next
week — appeared nowhere at all, on a page whose entire power section exists to
make it last.

The right-hand end of the footer (`STAT_X` in the layout, `STATUS=0` to turn it
off) carries two things:

- how full this Kindle is, from `lipc-get-prop com.lab126.powerd battLevel`,
  asked on the tier that draws the footer and nowhere else. Below 20 % and not
  charging it is the only thing there, larger, on a black plate;
- **which mode it is actually in**, not the one `POWER` names: a panel in
  `POWER=suspend` that is inside its wake window is awake, and that is the one
  thing somebody standing in front of it wants confirmed before they start
  tapping. Only that mode: the window is what holds the machine up and it holds
  nothing else, so under `POWER=wifi` the radio is still cut between fetches
  while it is open and the footer goes on saying so. `MODE_LBL` carries the
  three words, so they can be set in any language. On the charger the word is
  *charging*.

When the collector was last heard from is on the strip over the readings.

Left-aligned at `STAT_X`, like everything else here: FBInk will not say how
wide it drew a string, so there is no right edge to align to.

## Numbers nobody has confirmed

Three separate ways the panel could show a reading as current when it was not,
all of them silent:

**A failed fetch left the previous readings in place** and repainted them,
unchanged, every `DATA_EVERY` minutes for as long as the collector stayed down.
The only thing on the panel that could have said otherwise was the age inside
`Z_SUB` — which is part of the payload and was frozen with it. A dead collector
and a calm afternoon looked identical. `data_stale()` decides now, and a stale
readings zone is drawn in one grey pen (`DIM`) under a black strip with the time
of the last good fetch (`stale_banner()`). It used to give the readings up for a
notice; an hour-old room temperature is worth more than a sentence about WiFi,
as long as nobody can take it for the present one. **One failed fetch is not a verdict**: `STALE_AFTER` (2) consecutive
failures are, the first of them retried after `DASH_RETRY_S` (4 s), because a single wifi hiccup should not make the page flinch when
the numbers are five minutes old and the next tier will almost certainly work.

**`load_kv()` only ever assigns.** A place the collector stops sending — a
sensor whose node went flat, a group switched off in the web UI — kept the
value it last reported, with no age against it and nothing to tell it from a
live reading. `zones_forget()` takes the previous payload's places back out of
the shell before the new one is read; the names come from the lists the last
payload sent, because `Z_<PLACE>_*` is a family the collector names rather than
a fixed set.

**Half a payload parses perfectly.** `/kindle/data` is streamed off the ESP32
while it is also serving the web UI, to a ten-year-old reader on wifi, and
busybox wget does not always call a short read an error — so a payload cut off
partway lands on disk looking exactly like a whole one, and `wget -O` has
already truncated the good copy. Every key past the cut is simply absent: a
third of the page blank, with nothing to say why. This is the same failure the
BMP's own length field has caught for the chart since `graph_ok()`, on the
other endpoint, unasked for longer.

So the collector emits **`END=1`** as the last line of every payload, and
`payload_ok()` refuses one without it — fetching into `data.new` and moving it
into place only once it is whole, exactly as `fetch_graph()` does. A collector
too old to send it is held to `RES_H` instead, which is in the metadata block
two thirds of the way in: not proof, but it catches the cut that lands in the
readings, which is most of them.

## The last page, kept where a reboot cannot take it

`/tmp` is a ramdisk, so a reader that has just been switched on knows nothing:
no chart, no forecast, no week strip, and the one message it can draw is in
English because the language is a value the collector sends. If the collector
is down too — which is the same power cut, most of the time — that is the whole
page until it comes back.

So the payload is kept beside `dash.conf` as `last.txt`, written **on the full
tier only**, and only when a payload has actually been fetched since the
dashboard started: once an hour, not once a fetch, because this is FAT on the
eMMC and not tmpfs — and a reader whose collector is down is holding the cache
itself in `data.txt`, so saving it again would be an hourly rewrite of the same
bytes with another stamp appended each time. `cache_save()` appends `CACHED_AT`
and `CACHED_ON` so the page it draws can say how old it is — the day is put in
front of the time when the cache is not from today, because `17:40` under
three-day-old readings on a page whose own clock is live reads as this
afternoon. `cache_load()` explicitly undoes the freshness `load_data()`
assumes — the ages in that payload were computed at the collector before the
reader was switched off, so the readings are drawn as stale, in grey under
their time, while the chart, forecast and week strip below are worth having whatever
their age.

`settings.sh` reads the same file for one thing only: `RES_W`/`RES_H`, so that
its own screens are laid out for the panel they are on. Every one of them was
drawn at 600×800 coordinates whatever the reader, which on a Paperwhite meant
small type in the top-left corner of a mostly empty screen.

## When nobody has told it where the collector is

The address it is trying is the one the package shipped, nothing is answering
there, and no scan has ever been run. That is not a fault to report — it is the
first-run state, and the reader is standing in front of a device with no
keyboard. With `AUTO_FIND=1` the panel looks once, on its own, and says what it
found.

A scan is 254 addresses at a two-second timeout: half a minute or more of a
screen that does not change, which on e-ink is indistinguishable from a menu
entry that did nothing at all — the exact complaint this extension's logging
exists to answer. So `cmd_find` reports where it has got to after each batch,
into its own rectangle rather than by repainting the page: `say_lines()` clears
and flashes the whole panel, and a scan reporting that way would have flashed
the screen eleven times.

## Settings → Info

The same facts as `kual.log`, on the screen. Every fault reported against this
extension so far has been an installation one — no FBInk, the wrong folder, a
collector at another address — and every one of them was diagnosed by plugging
the reader into a computer and reading a log.

`settings.sh diag` prints the version, whether the dashboard is running, the
panel size, where FBInk was found, this Kindle's address and battery, the wifi
state, the collector address **and whether it answers**, the touchscreen device,
the power mode and which RTC holds the wake alarm, the intervals, and the quiet
hours. It is on the KUAL menu and on the tap menu's settings bar, because the
reader that needs it most is the one with no launcher.

## TLS

The forecast client uses `setInsecure()`, consistent with `HttpExporter` and
for the same reason: no CA bundle is shipped yet. On a LAN device fetching a
public forecast this is an accepted risk — the payload is not secret, and the
worst a MITM achieves is a wrong temperature on a bookshelf. It would not be
acceptable for anything carrying credentials, which is why the ingest path
never reaches outward.
