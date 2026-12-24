// ============================================================================
// kindle.js — the E-ink dashboard settings page (#settings_kindle)
//
// Reads and writes GET/POST /api/kindle/config and /api/kindle/slots. The page
// it configures is at /kindle and has no settings of its own: it is served to
// a reader with no JavaScript and a five-way pad, so a form there would be a
// worse version of this one.
//
// The two bitmask groups are built here rather than written out in the HTML
// partial, because the bit VALUES have to match src/core/Config.h and a list
// that names each bit next to its label is the only form in which that is
// checkable by eye. Getting one wrong would toggle the neighbouring setting,
// which is the kind of bug that looks like a rendering fault.
//
// ── WHAT THIS PAGE LEARNT THE HARD WAY ──────────────────────────────────────
//
// IT CONFIGURES A PICTURE, SO IT SHOWS THE PICTURE. Every question this form
// asks — what does Bold do, how tall is the boxed clock, did switching that
// region off leave a hole — used to be answerable only by saving, walking to
// the reader, and waiting for it to repaint. The panel is drawn beside the
// form now, at its own coordinates, from the values in the form rather than
// from the ones on the device: a change is visible before it is saved.
//
// AND IT IS THE NAVIGATION. Tap a region in it and that region opens. The
// alternative was what this replaced: an ASCII diagram in the markup doing the
// job of saying where things are, a table of thirteen rows of switches, and
// eleven always-open place editors further down — about a hundred controls in
// one scroll, with no way to tell which of them drew the thing you were
// looking at.
//
// ONE SAVE. There were two, over two working copies, with nothing on screen
// saying which covered what: editing a place and pressing the Save at the foot
// of the page stored nothing and said "Saved". The bar at the bottom counts
// what is unsaved and writes all of it — both endpoints, one message.
// ============================================================================

// ── The page, zone by zone ──────────────────────────────────────────────────
//
// ONE ROW PER REGION OF THE PANEL, IN THE ORDER THE PANEL DRAWS THEM, and
// everything about a region inside that row: whether it is drawn, whether its
// figures are heavy, and which reading fills it. Those three used to be three
// separate lists, in three different orders, naming the same regions
// differently — "the grid" appeared in two of them, the forecast in one and
// was not configurable at all — so answering "where do I turn this on" meant
// holding the whole layout in your head and guessing which list owned it.
//
// Every KSHOW bit and every KBOLD bit appears here exactly once, which is what
// makes the mapping checkable by eye against src/core/Config.h, and what
// tests/web/drive_kindle_page.py counts.
//
//   show:  KSHOW_* bit; 0 = always drawn; -1 = a build-time module.
//   bold:  KBOLD_* bit; 0 = no weight of its own.
//   slot:  the one place this region draws; slots: the several it draws.
//   head:  "out"|"in" — the group heading drawn above this region.
//   fill:  ["jump", elementId, label]  a control further down this page
//          ["link", href, label]       the page that owns it
//          ["text", sentence]          nothing configures it
//   Each region's hit target on the preview comes from kdPvBoxes(), which
//   places it where the layout put the region. THEY MUST NOT OVERLAP: the
//   headline's number and the value beside it share a baseline on the real
//   panel, and boxes drawn to match that left the headline's target almost
//   entirely underneath its neighbour's — a region you could only open by
//   aiming at its edge. The three rows that are not regions at all (the
//   tendency arrow, captions, units) get no box, because there is no one
//   place on the panel to point at.
"use strict";

var KD_ZONES = [
  { id:"hero", name:"Headline",
    where:"Top left. The largest number on the page.",
    show:0, bold:0x0001, slot:"hero", head:"out" },

  { id:"big", name:"Beside the headline",
    where:"Shares the headline's baseline, after a slash.",
    show:0x0001, bold:0x0002, slot:"big" },

  { id:"sub", name:"24-hour low-to-high",
    where:"The small line under the headline, with the reading's age.",
    show:0x0008, bold:0,
    fill:["text","Follows the headline's sensor."] },

  { id:"grid", name:"The grid",
    where:"Under that line — up to six, in whichever rows set them largest.",
    show:0x0002, bold:0x0004, slots:["g1","g2","g3","g4","g5","g6"],
    fill:["jump","kd-card-size","How large they are set"] },

  { id:"tend", name:"Pressure tendency arrow",
    where:"After a pressure reading, wherever one is placed.",
    show:0x0004, bold:0,
    fill:["text","Switched on per place, under “Tendency arrow” — this is the master switch for all of them."] },

  { id:"clock", name:"Clock",
    where:"Top right, above the indoor row; on its side, top left beside the week.",
    // A bit of the page's mask like the others, but the collector keeps it
    // apart and the save posts it as `clock` — see kdFormBody().
    show:0x0100, bold:0x0008,
    fill:["jump","kd-card-clock","Style, time and date"] },

  { id:"inrow", name:"Indoor row",
    where:"Under the clock — up to three readings, sized to fill the column.",
    show:0x0010, bold:0x0010, slots:["in1","in2","in3"], head:"in",
    fill:["jump","kd-card-size","How large they are set"] },

  { id:"chart", name:"24-hour trend chart",
    where:"Full width, under the two columns.",
    show:0x0020, bold:0,
    fill:["text","Drawn from the stored history of the outdoor and indoor sensors named under “The reader”."] },

  { id:"fc", name:"Weather forecast",
    where:"Under the chart: the condition, and three outlook columns.",
    // NO BOX on a page with no forecast: the band is where the readings above
    // went, so there is nothing to point at. The row stays in the list — its weight
    // switch is a bit of the mask, and a bit with no checkbox in the DOM is a
    // bit dropped on the next Save.
    show:-1, bold:0x0040,
    fill:["link","#settings_modules","Provider, place and outlook"] },

  { id:"week", name:"Week strip",
    where:"The seven days above the footer, today knocked out in black.",
    show:0x0040, bold:0x0080,
    fill:["jump","kd-card-week","The calendar or the forecast, and how its cells are drawn"] },

  { id:"batt", name:"Low-battery badge",
    where:"Beside the outdoor heading, when a node is nearly flat.",
    show:0x0080, bold:0,
    fill:["link","#settings_nodes","Which nodes report a battery"] },

  // The last two are not regions. They are the two things that appear inside
  // every region, and they own a weight bit each — which is why they used to
  // sit in a "Weight" list alongside eight regions, reading as if they were
  // places on the panel.
  { id:"cap", name:"Captions", span:true,
    where:"The small grey heading above every value, and the two column headings.",
    show:0, bold:0x0100,
    fill:["text","Worded per place, in the region that draws it."] },

  { id:"unit", name:"Units", span:true,
    where:"The suffix after a number — °, %, hPa.",
    show:0, bold:0x0020,
    fill:["jump","kd-card-units","Which units"] }
];

// Kept for the round-trip: kdMaskOf() walks these to collect the checkboxes
// the rows above rendered, and they are the list the firmware's constants are
// compared against. Derived from KD_ZONES rather than written twice, so a zone
// added to the list cannot be left out of the save.
function kdBitsOf(field) {
  var out = [];
  for (var i = 0; i < KD_ZONES.length; i++) {
    var bit = KD_ZONES[i][field];
    if (bit > 0) out.push([bit, KD_ZONES[i].name]);
  }
  return out;
}
var KD_BOLD = kdBitsOf("bold");
var KD_SHOW = kdBitsOf("show");

// EVERY BIT'S CHECKBOX STAYS IN THE DOM, open row or not — the switches sit on
// the row itself rather than inside the part that expands. That is what keeps
// the masks collectable in one walk, and it is also the right form: whether a
// region is drawn at all is the thing worth seeing without opening anything.
function kdMaskOf(defs, prefix) {
  var mask = 0;
  for (var i = 0; i < defs.length; i++) {
    var el = document.getElementById(prefix + defs[i][0]);
    if (el && el.checked) mask |= defs[i][0];
  }
  return mask;
}

function kdMsg(text, kind) {
  showMsg("kd-msg",
          "<div class='alert alert-" + (kind === "ok" ? "success" : "error") + "'>" +
          kdEsc(text) + "</div>", true);
}

function kdEsc(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g, function (c) {
    return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c];
  });
}

function kdSet(id, value) {
  var el = document.getElementById(id);
  if (el) el.value = String(value);
}

// The sensor the page is pointed at, chosen in its list even when
// /api/sensors did not name it (a node that has not reported since a restart,
// or a list that failed to load): with no option for it the select reads ""
// and the next Save would put the page back on the default. The built-in
// name the collector sends for an unset one is the list's "Default".
function kdSetSensor(id, value, dflt) {
  var el = document.getElementById(id);
  if (!el) return;
  value = value || "";
  if (value === dflt) value = "";
  var have = false;
  for (var i = 0; i < el.options.length; i++) if (el.options[i].value === value) have = true;
  if (value && !have) {
    var o = document.createElement("option");
    o.value = value;
    o.textContent = kdSensorLabel(value) + " " + kdI18n("notReporting");
    el.appendChild(o);
  }
  el.value = value;
}

function kdVal(id, fallback) {
  var el = document.getElementById(id);
  return el ? el.value : fallback;
}

// ============================================================================
// The working copy
// ============================================================================
// Nothing is sent until Save, so filling in four places is one request rather
// than four and the device can never end up holding half an edit.
var kdZones   = {};     // the eleven places, keyed by place
var kdOrder   = [];     // [{key, group, role}] from the firmware's own enum
var kdSensors = [];     // [{id, name, metrics: []}]
var kdGroups  = { out: "", in: "" };               // the reader's headings
var kdGroupPh = { out: "OUTSIDE", in: "INSIDE" };  // what "" renders as
// The place flags — KSLOTF_* in src/web/KindleSlots.h, which /api/kindle/slots
// does not send.
var kdFlags   = { bold: 1, unit: 2, age: 4, trend: 8, heavy: 16, inv: 32, line: 128 };
var kdInks    = [];     // [{id, css}] from the firmware's own enum
var kdAutoDec = 255;
var kdOpen    = "hero"; // which row is expanded
// Did the DEVICE's places actually arrive? Everything else on this page has a
// sensible empty state; the eleven places do not. An empty kdZones is
// indistinguishable from "eleven empty places", and one Save then posts that
// over a layout nobody has seen — which is a new failure the single Save
// button introduced, because the slots used to have a Save of their own that
// this reader would never have pressed.
// null until the first read answers either way — the rows are drawn once
// before kdLoaded goes up, and "not read yet" must not print the warning.
var kdSlotsOk = null;
var kdBase    = "";     // the snapshot Save/Discard measure against
var kdLoaded  = false;

// The grey levels, in the firmware's order. Named here rather than derived
// from the hex, because "#777" is not a word anybody wants in a dropdown.
var KD_INK_NAME = ["ruleInk3", "ruleInk2", "ruleInk1", "ruleInk0"];   // kindle.* keys

// What each place is FOR, in the reader's terms. The firmware sends the keys
// and the roles; the wording is the form's own business.
var KD_SLOT_TEXT = {
  hero: ["slotHero", "slotHeroHint"], big: ["slotBig", "slotBigHint"],
  g1: ["slot1"], g2: ["slot2"], g3: ["slot3"], g4: ["slot4"], g5: ["slot5"], g6: ["slot6"],
  in1: ["slot1", "slotIn1Hint"], in2: ["slot2"], in3: ["slot3", "slotIn3Hint"]
};

// ── Example readings, for the preview ───────────────────────────────────────
// THE LAYOUT IS WHAT THE PREVIEW IS FOR, not the weather: it answers "where
// will this land and how wide is it", and the device's own /kindle page — one
// click away in the header — answers "what does it say right now". So the
// figures are representative ones per metric, and the preview says so.
var KD_SAMPLE = {
  temperature:"8.4", humidity:"71", humidity_amb:"68", pressure:"1008",
  dew_point:"3.1", aqi:"42", co2:"640", pm25:"12", pm10:"18", voc:"0.4",
  lux:"320", battery:"3.91", rssi:"-68", rain:"0.2", wind:"5"
};
// HOW THE DEVICE FORMATS EACH ONE — decimals and the unit it prints — mirrored
// from KD_METRIC_STYLE in src/web/KindleSlots.h, which is what the panel reads.
// "Automatic" decimals is that table's number, NOT the decimals control on this
// page: that control is the temperature's, and the firmware applies it to
// temperatures and to nothing else. Without this the preview drew "640.0 ppm"
// and "71.0 %" — over-stating the width of every integer reading on a page
// whose whole question is what fits.
var KD_METRIC = {
  temperature:{ d:1, u:"°" },      humidity:{ d:0, u:"%" },
  humidity_amb:{ d:0, u:"%" },     dew_point:{ d:1, u:"°" },
  pressure:{ d:0, u:"" },          aqi:{ d:0, u:"" },
  co2:{ d:0, u:"ppm" },            eco2:{ d:0, u:"ppm" },
  iaq:{ d:0, u:"" },               tvoc_est:{ d:0, u:"ppb" },
  tvoc:{ d:0, u:"ppb" },           pm1:{ d:0, u:"µg/m³" },
  pm25:{ d:0, u:"µg/m³" },         pm4:{ d:0, u:"µg/m³" },
  pm10:{ d:0, u:"µg/m³" },         lux:{ d:0, u:"lx" },
  uva:{ d:1, u:"" },               uvb:{ d:1, u:"" },
  rain:{ d:1, u:"mm" },            rain_rate:{ d:1, u:"mm/h" },
  rain_total:{ d:1, u:"mm" },      wind:{ d:1, u:"" },
  wind_speed:{ d:1, u:"" },        wind_direction:{ d:0, u:"°" },
  soil_moisture:{ d:0, u:"%" },    flow_rate:{ d:1, u:"" },
  battery_voltage:{ d:2, u:"V" },  battery_percent:{ d:0, u:"%" },
  battery_days:{ d:0, u:"d" }
};
// What a metric not in that table falls back to: the firmware uses one decimal
// and whatever unit the reading itself carried, which this page does not have —
// so these are the sensible guesses for the machine metrics a node also sends.
var KD_UNIT = {
  battery:"V", rssi:"dBm", voc:"ppb", wind:"m/s"
};

function kdSlot(key) {
  if (!kdZones[key]) {
    kdZones[key] = { sensor:"", metric:"", label:"", shown:"",
                     flags:kdFlags.unit, decimals:kdAutoDec, ink:0 };
  }
  return kdZones[key];
}

function kdMetricsFor(sensorId) {
  for (var i = 0; i < kdSensors.length; i++) {
    if (kdSensors[i].id === sensorId) return kdSensors[i].metrics || [];
  }
  return [];
}

// The reader's own name for a sensor where they gave it one, because the id is
// the less human of the two and the zone editors used to show only the id
// while the two dropdowns under "The reader" showed both.
function kdSensorLabel(id) {
  for (var i = 0; i < kdSensors.length; i++) {
    if (kdSensors[i].id === id) {
      return kdSensors[i].name ? (id + " — " + kdSensors[i].name) : id;
    }
  }
  return id;
}

// ============================================================================
// The panel, drawn at its own coordinates
// ============================================================================
// Every number below is the number kindle/layout/600x800.conf carries, so the
// preview and the FBInk panel cannot drift on where a thing sits. The browser
// page at /kindle is laid out from the same design.

// How wide a string comes out.
//
// THE COLLECTOR MEASURES THIS FOR THE REAL PANEL — kdAdvanceMille() sends the
// advance of every value in thousandths of the type size, precisely because
// FBInk will not report it and a layout that guesses puts the headline's
// second value through the divider. This is that measurement, estimated per
// character for a lining-figure serif: enough for a preview, and the reason
// the preview needs nothing from the device to draw one.
var KD_EM = {
  "0":.52,"1":.52,"2":.52,"3":.52,"4":.52,"5":.52,"6":.52,"7":.52,"8":.52,
  "9":.52,".":.26,",":.26,"-":.33,"°":.40,"%":.80," ":.25,"/":.30,":":.28
};
function kdTw(text, size) {
  var t = String(text == null ? "" : text), w = 0;
  for (var i = 0; i < t.length; i++) {
    w += (KD_EM[t[i]] !== undefined ? KD_EM[t[i]] : 0.50) * size;
  }
  return Math.round(w);
}

function kdPvInk(n) {
  for (var i = 0; i < kdInks.length; i++) if (kdInks[i].id === n) return kdInks[i].css;
  return ["#000000","#444444","#777777","#aaaaaa"][n] || "#000000";
}

// The page's own words in the language it is set to — not this form's. "As
// built" is whatever the collector said it resolves to.
var kdLangBuilt = 0;
function kdPvW(en, bg) {
  var l = kdVal("kd-lang", "0") | 0;
  return (l || kdLangBuilt) === 2 ? bg : en;
}

// Inside a place set white on black (kdPvPlate), every string is white.
var kdPvInvOn = false;
function kdT(x, y, size, text, o) {
  if (text === "" || text == null) return "";
  o = o || {};
  return "<i style='left:" + x + "px;top:" + y + "px;font-size:" + size + "px;color:" +
    (kdPvInvOn ? "#ffffff" : (o.ink || "#111111")) +
    // Extra bold is drawn once on a black plate, as the panel draws it.
    ";font-weight:" + (o.heavy && !kdPvInvOn ? 900 : (o.bold || o.heavy ? 600 : 400)) +
    (o.heavy && !kdPvInvOn ? ";text-shadow:.025em 0 0 currentColor,-.025em 0 0 currentColor" : "") +
    (o.ls ? ";letter-spacing:" + o.ls + "px" : "") + "'>" + kdEsc(text) + "</i>";
}
// A place's black plate, when it asked to be white on black: zone_plate()
// in update_dash.sh. Turns the strings after it white until kdPvPlateEnd().
function kdPvPlate(z, x, y, w, h) {
  if (!(z.flags & kdFlags.inv)) return "";
  kdPvInvOn = true;
  return "<u style='left:" + x + "px;top:" + y + "px;width:" + w + "px;height:" + h +
         "px;background:#000'></u>";
}
function kdPvPlateEnd() { kdPvInvOn = false; }
// A 24 h line behind figures — graph.bmp?line=1 — white on black when it
// is drawn on a place's plate.
function kdPvLine(x, y, w, hh, sw) {
  return "<svg style='left:" + x + "px;top:" + y + "px;width:" + w + "px;height:" + hh +
         "px' viewBox='0 0 560 100' preserveAspectRatio='none' aria-hidden='true'>" +
         "<polyline points='0,70 70,78 140,84 210,62 280,36 350,22 420,30 490,48 560,40'" +
         " fill='none' stroke='" + (kdPvInvOn ? "#777777" : "#c0c0c0") + "' stroke-width='" +
         sw + "' vector-effect='non-scaling-stroke'/></svg>";
}
function kdBox(x, y, w, h, cls) {
  return "<u class='" + cls + "' style='left:" + x + "px;top:" + y + "px;width:" +
         w + "px;height:" + h + "px'></u>";
}

// A dividing line as the reader set them (kd-rulew / kd-rulei / kd-rules):
// kdSkinCss() for the page and rule_*() in update_dash.sh for the panel draw
// the same one. Across when w >= h, down otherwise; `soft` is the rule under
// the clock, one step lighter.
function kdRl(x, y, w, h, soft) {
  var wt = (kdVal("kd-rulew", "0") | 0) + 1;
  var ink = Math.min(3, Math.max(0, kdVal("kd-rulei", "0") | 0));
  var st = ["solid", "dashed", "dotted"][kdVal("kd-rules", "0") | 0] || "solid";
  var col = ["#000000", "#444444", "#777777", "#aaaaaa", "#d8d8d8"][3 - ink + (soft ? 1 : 0)];
  var across = w >= h;
  return "<u style='left:" + x + "px;top:" + y + "px;width:" + (across ? w : 0) +
         "px;height:" + (across ? 0 : h) + "px;" + (across ? "border-top:" : "border-left:") +
         wt + "px " + st + " " + col + "'></u>";
}

// The newest reading of each sensor and metric, from /api/latest: what the
// panel would print, so the preview prints it too. A place nothing has reported
// for keeps its example.
var kdLive = {};
function kdLiveLoad() {
  return fetchWithTimeout("/api/latest", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(function (d) {
      if (!d || !d.items) return;
      kdLive = {};
      d.items.forEach(function (it) {
        if (typeof it.value === "number" && isFinite(it.value))
          kdLive[it.id + "|" + it.metric] = it.value;
      });
      if (!kdLoaded) return;
      // Not from under somebody typing a caption: the rows are built again
      // with their next change anyway.
      var box = document.getElementById("kd-zones");
      if (!box || !box.contains(document.activeElement)) kdRenderZones();
      kdRenderPreview();
    })
    .catch(function () { /* the examples stay */ });
}

function kdPvValue(z) {
  if (!z.sensor || !z.metric) return "";
  var live = kdLive[z.sensor + "|" + z.metric];
  // The raw humidity is drawn corrected for the box's own heat when the sensor
  // sends that too — kdLastOffer().
  if (z.metric === "humidity" && kdLive[z.sensor + "|humidity_amb"] !== undefined)
    live = kdLive[z.sensor + "|humidity_amb"];
  var v = live !== undefined ? String(live) : KD_SAMPLE[z.metric];
  if (v === undefined) return "42";
  // Pressure is re-united here rather than re-formatted: the unit it is shown
  // in decides both the number and its decimals, exactly as the firmware does.
  if (z.metric === "pressure") {
    var n = parseFloat(v), u = kdVal("kd-press", "0") | 0;
    if (u === 1) return String(Math.round(n * 0.750062));
    if (u === 2) return (n * 0.02953).toFixed(2);
    return String(Math.round(n));
  }
  var st = KD_METRIC[z.metric];
  var dec = (z.decimals === kdAutoDec) ? (st ? st.d : 1) : (z.decimals | 0);
  // The decimals control predates the places and still wins for temperatures,
  // which is what the firmware does with it — and only for those.
  if (z.metric === "temperature") dec = kdVal("kd-dec", "1") | 0;
  // No "-0.0": see kdTrimNegZero().
  return parseFloat(v).toFixed(dec > 3 ? 3 : dec).replace(/^-(0(\.0+)?)$/, "$1");
}
function kdPvUnit(z) {
  if (!(z.flags & kdFlags.unit) || !z.metric) return "";
  if (z.metric === "pressure") return ["hPa","mmHg","inHg"][kdVal("kd-press","0") | 0];
  var st = KD_METRIC[z.metric];
  if (st) return st.u;
  return KD_UNIT[z.metric] || "";
}
function kdPvCaption(z) { return z.label || z.shown || ""; }
// The wall page's grid sets a unit by its caption, "PRESSURE / hPa", and the
// figures alone below — all but ° and %, which stay on the value
// (kdUnitToCaption() in KindleDashboard.cpp).
function kdPvUnitToCaption(u) { return !!u && u !== "°" && u !== "%"; }
// What a figure is sized by: kdFigAdvance() in KindleFlow.h.
function kdPvFigAdvance(t) {
  return kdAdvanceMille(t) + (String(t).match(/[0-9]/g) || []).length * 120;
}
function kdPvClock() { return (kdVal("kd-time","0") | 0) === 2 ? "5:40pm" : "17:40"; }
function kdPvDate() {
  return [kdPvW("27 august", "27 август"), kdPvW("august 27", "август 27"),
          "27.08.2026", "2026-08-27"][kdVal("kd-date","0") | 0];
}

// ── Where everything goes: src/web/KindleFlow.h, again ─────────────────────
// The page is not two fixed layouts any more. The collector works out, on
// every render, where each section goes and how large each reading is set
// from what is on the page — which sections are on, whether there is a
// forecast, how many places have a reading and how wide the widest thing each
// can print is — and sends the result to both renderers. This is that same
// calculation, rule for rule, so the preview can draw the page the form
// describes before it is saved. tools/check_kindle_flow_parity.py runs both
// over the same inputs and fails CI on the first number they disagree on;
// change one, change the other.
//
// C's integer division truncates toward zero; kdQ() is that, and every
// division below goes through it so the two agree to the pixel.
function kdQ(a, b) { return (a / b) | 0; }
function kdScaleG(v, g) { return kdQ(v * g + 500, 1000); }

var KDF = {
  FOOT_Y:764, WEEK_H:88, FC_H:124, TOP_Y:20, CHART_ABOVE:26, CHART_BELOW:24,
  CHART_MIN:220, TOP_MIN:262, TOP_GROWN:386, COL_L:270, COL_R:252, CL_Y:26,
  HERO_Y:38, CELL_PAD:6, IN_CAP_W:66, GRID_GAP:6, FIG_SIZE:620, BIG_MIN:28, HERO_MIN:40,
  GROW_MAX:1180, GROW_CLOCK:1146, GROW_BIG:1090, GROW_SUB:1120, SUB_MIN:14,
  LAND_FOOT_Y:564, LAND_X1:782, LAND_COL:300, LAND_SEP:328, LAND_CLOCK:840,
  LAND_ROW_W:77, IN_H:102, LAND_GROW_MIN:640, OL_PITCH:92, BIG_SZ:52,
  WALL_X1:582, WALL_W:564, WALL_COL:352, WALL_SEP:376, WALL_RX:394, WALL_LAB:22,
  WALL_HERO:160, WALL_BIG:96, WALL_SUB:22, WALL_BAND:200, WALL_CLOCK:1300,
  WALL_CLOCK_1:1500, WALL_FC_ICON:100, WALL_FC_TEXT:24, WALL_FC_TEMP:58, WALL_FC_WIND:18,
  WALL_HEAD_GAP:28, WALL_SLASH_W:54, IN_V_GAP:10,
  FC_TEMP_ADV:4 * 620 + 2 * 330 + 330 + 2 * 330
};

// kdAdvanceMille(): a string's width in thousandths of its type size. The C
// walks UTF-8 bytes; this walks code points to the same answer.
function kdAdvanceMille(s) {
  var t = String(s == null ? "" : s), total = 0;
  for (var i = 0; i < t.length; i++) {
    var c = t.charCodeAt(i), w;
    if (c >= 0xDC00 && c <= 0xDFFF) continue;     // the second half of a pair
    if (c >= 0x80 && c < 0xC0)            w = c === 0xB0 ? 330 : (c === 0xB5 ? 520 : 550);
    else if (c >= 0xC0)                   w = 620;
    else if (c >= 48 && c <= 57)          w = 500;
    else if (".,:'".indexOf(t[i]) >= 0)   w = 260;
    else if ("-+/".indexOf(t[i]) >= 0)    w = 330;
    else if (c === 32)                    w = 250;
    else if (c === 37)                    w = 800;
    else if (c >= 65 && c <= 90)          w = 620;
    else if (c >= 97 && c <= 122)         w = 500;
    else                                  w = 550;
    total += w;
  }
  return total;
}

function kdFlowMinDigits(metric, unit) {
  if (!metric) return 0;
  if (metric === "temperature" || metric === "dew_point") return 2;
  if (["humidity","humidity_amb","soil_moisture","battery_percent",
       "wind_direction"].indexOf(metric) >= 0) return 3;
  if (metric === "pressure") return unit === "mmHg" ? 3 : (unit === "inHg" ? 2 : 4);
  if (["co2","eco2","tvoc","tvoc_est"].indexOf(metric) >= 0) return 4;
  if (metric === "lux") return 5;
  if (["aqi","iaq","pm1","pm25","pm4","pm10","battery_days"].indexOf(metric) >= 0) return 3;
  if (["rain","rain_rate","rain_total","wind","wind_speed","flow_rate",
       "uva","uvb"].indexOf(metric) >= 0) return 2;
  return 0;
}

// assumeSign === false: no sign reserved, not even the reading's own — see
// kdFlowFirstInAdvance().
function kdFlowWorstAdvance(metric, text, unit, arrow, assumeSign) {
  var p = String(text == null ? "" : text), neg = false, worst = "", k = 0;
  if (p[0] === "-" || p[0] === "+") { neg = p[0] === "-"; p = p.slice(1); }
  while (k < p.length && p.charCodeAt(k) >= 48 && p.charCodeAt(k) <= 57) k++;
  var need = Math.max(1, Math.max(k, kdFlowMinDigits(metric, unit)));
  if (assumeSign !== false && (neg || metric === "temperature" || metric === "dew_point")) worst = "-";
  for (var i = 0; i < need; i++) worst += "0";
  worst += p.slice(k);
  return kdFlowFieldAdvance(worst, unit, arrow);
}

// The indoor row's first place — kdFlowFirstInAdvance() in KindleFlow.h: an
// indoor temperature without the reserved minus, by what it prints only when
// that is wider (below -9.9), so crossing zero does not re-lay the row.
function kdFlowFirstInAdvance(metric, text, unit, arrow) {
  if (metric !== "temperature") return kdFlowWorstAdvance(metric, text, unit, arrow);
  return Math.max(kdFlowWorstAdvance(metric, text, unit, arrow, false),
                  kdFlowFieldAdvance(text, unit, arrow));
}

// The value beside the headline as it is sized: two figures, a sign where
// the metric has one — kdFlowPairAdvance() in KindleFlow.h.
function kdFlowPairAdvance(metric, text, unit, arrow) {
  var p = String(text == null ? "" : text), neg = false, k = 0;
  if (p[0] === "-" || p[0] === "+") { neg = p[0] === "-"; p = p.slice(1); }
  while (k < p.length && p.charCodeAt(k) >= 48 && p.charCodeAt(k) <= 57) k++;
  var sized = (neg || metric === "temperature" || metric === "dew_point") ? "-" : "";
  return kdFlowFieldAdvance(sized + "00" + p.slice(k), unit, arrow);
}

// A value with its unit and arrow, each figure at KDF.FIG_SIZE — see
// kdFlowFieldAdvance() in KindleFlow.h.
function kdFlowFieldAdvance(text, unit, arrow) {
  text = String(text == null ? "" : text);
  var figs = text.replace(/[^0-9]/g, "").length;
  var adv = kdAdvanceMille(text) + figs * (KDF.FIG_SIZE - 500);
  if (unit) {
    if (unit === "°")    adv += kdQ(330 * 34, 100);
    else if (unit === "%")    adv += kdQ(800 * 42, 100);
    else                      adv += kdQ((250 + kdAdvanceMille(unit)) * 42, 100);
  }
  if (arrow) adv += 350;
  return adv;
}

function kdFlowSplit(n, r) {
  var base = kdQ(n, r), extra = n - base * r, rows = [];
  for (var i = 0; i < r; i++) { rows.push(base + (extra > 0 ? 1 : 0)); if (extra > 0) extra--; }
  return rows;
}

function kdFlowInNeed(s1, a1, adv, m) {
  var w = kdQ(s1 * a1, 1000) + KDF.CELL_PAD, s2 = kdQ(s1 * 6, 10);
  for (var i = 1; i < m; i++) {
    var a = adv[i] || 1000;
    w += Math.max(kdQ(s2 * a, 1000) + KDF.CELL_PAD, KDF.IN_CAP_W);
  }
  return w;
}

function kdFlowType(g, f) {
  var K = KDF;
  f.grow    = g;
  f.labSz   = g >= K.GROW_BIG ? 15 : 14;
  f.heroSz  = kdScaleG(88, g);
  f.bigSz   = kdScaleG(K.BIG_SZ, Math.min(g, K.GROW_BIG));
  f.headGap = kdScaleG(8, g);
  f.slashW  = kdScaleG(22, g);
  f.subSz   = Math.max(K.SUB_MIN, kdScaleG(17, Math.min(g, K.GROW_SUB)));
}

function kdFlowClockSizes(gc, f) {
  f.clGrow = gc;
  f.clSize = kdQ(96 * gc, 1000);  f.clBoxed = kdQ(84 * gc, 1000);
  f.clRuled = kdQ(72 * gc, 1000); f.clRuledPad = kdQ(16 * gc, 1000);
  f.clDated = kdQ(66 * gc, 1000); f.clDateSz = kdQ(15 * gc, 1000);
  f.clDateGap = kdQ(6 * gc, 1000);
  f.clH = f.clSize + 1;
}

// The headline and the value beside it made to fit their column — see
// kdFlowHeadFit() in KindleFlow.h.
function kdFlowHeadFit(inp, f) {
  if (!inp.heroAdv) return;
  var hA = inp.heroAdv, bA = inp.bigAdv || 0, hero = f.heroSz, big = f.bigSz;
  var bS = bA ? (inp.bigFitAdv || bA) : 0, bW = Math.max(bA, bS);
  var room = f.colLW - (bA ? f.headGap + f.slashW : 0);
  while (hero > KDF.HERO_MIN && kdQ(hero * hA, 1000) + kdQ(big * bS, 1000) > room) hero--;
  while (bA && big > KDF.BIG_MIN && kdQ(hero * hA, 1000) + kdQ(big * bS, 1000) > room) big--;
  var turn = false;
  while (kdQ(hero * hA, 1000) + (bA ? kdQ(big * bW, 1000) : 0) > room) {
    turn = !turn;
    if (bA && big > KDF.BIG_MIN && (turn || hero <= KDF.HERO_MIN)) big--;
    else if (hero > KDF.HERO_MIN) hero--;
    else if (bA && big > KDF.BIG_MIN) big--;
    else break;
  }
  f.heroSz = hero; f.bigSz = big;
}

function kdFlowOutdoor(inp, bot, f) {
  var K = KDF;
  kdFlowHeadFit(inp, f);
  var air = Math.max(0, f.grow - 1000);
  f.subY = f.heroY + f.heroSz + 2 + kdQ(air * 14, K.GROW_MAX - 1000);
  var gridTop = inp.sub ? f.subY + f.subSz + 13 + kdQ(air * 6, K.GROW_MAX - 1000) : f.subY;
  kdFlowGrid(inp, gridTop, bot, f);
}

// The grid between gridTop and bot, f.colLW across — kdFlowGrid().
// `only`: the one number of rows to use rather than a search (the wall page).
function kdFlowGrid(inp, gridTop, bot, f, only) {
  var K = KDF, r, c;
  f.gridRows = []; f.gridY = gridTop; f.gridRowH = 0; f.gridValSz = 0;
  var n = Math.min(6, inp.nGrid);
  if (n > 0) {
    var areaH = bot - gridTop, cap = f.heroSz;
    var rMin = kdQ(n + 2, 3), best = -1, bestR = only || rMin;
    for (r = only || rMin; r <= (only || n); r++) {
      var rows = kdFlowSplit(n, r), pitch = kdQ(areaH, r);
      var v = pitch - f.labSz - 4 - K.GRID_GAP, at = 0;
      for (var k = 0; k < r; k++) {
        var cellW = kdQ(f.colLW, rows[k]) - K.CELL_PAD;
        for (c = 0; c < rows[k]; c++, at++) {
          v = Math.min(v, kdQ(cellW * 1000, inp.gridAdv[at] || 1000));
        }
      }
      var vw = v;
      v = Math.min(v, cap);
      if (r === rMin && !only) {
        var floorV = rows[0] >= 3 ? 27 : 34;
        v = Math.max(v, Math.min(floorV, pitch - f.labSz - 4 - K.GRID_GAP, kdQ(vw * 112, 100)));
      }
      if (v > best || (v === best && n % r === 0 && (r < n || n <= 3))) { best = v; bestR = r; }
    }
    f.gridRows = kdFlowSplit(n, bestR);
    f.gridValSz = Math.max(kdQ(best * kdPct(inp.outPct), 100), 10);
    f.gridRowH = kdQ(areaH, bestR);
    f.gridY = gridTop + Math.max(0, kdQ(f.gridRowH - (f.labSz + 4 + f.gridValSz), 2));
  }
}

// A size setting's per cent; 0 or missing is the most that fits.
function kdPct(p) { return p ? p : 100; }

function kdFlowIndoor(inp, bot, f) {
  var K = KDF, i;
  var air = Math.max(0, f.grow - 1000), W = f.inW - 12;
  f.inLabY = f.inRuleY + 10 + kdQ(air * 4, K.GROW_MAX - 1000);
  f.inValSz1 = f.inValSz = 0; f.inW1Pm = 1000; f.inStack = false; f.inCol = false;
  f.inValY = f.inVal2Y = f.inVal3Y = f.inLabY + f.labSz + 18;
  var m = Math.min(3, inp.nIn);
  if (m === 0) return;
  var top = f.inLabY + f.labSz + 18, ah = bot - top, cap = kdScaleG(88, f.grow);
  var a1 = inp.inAdv[0] || 1000, pct = kdPct(inp.inPct), s1, s, wR, stackH;
  var colTop = f.inLabY + f.labSz + 6;
  var a2 = Math.max(inp.inAdv[1] || 1000, inp.inAdv[2] || 1000), c1 = 0, cs = 0, t;
  // The two beside it give way first, from six tenths of it down to half —
  // the largest the width and the column's height allow, worked out, then
  // checked, as in KindleFlow.h.
  if (m === 3 && !f.land && inp.inColOk !== false) {
    var room = bot - colTop, sH = kdQ(room - 6, 2) - f.labSz - 4, w1, sW;
    for (t = Math.min(cap, ah); t >= 20 && !c1; t--) {
      w1 = kdQ(t * a1, 1000) + K.CELL_PAD;
      if (w1 + K.IN_CAP_W > W) continue;
      sW = kdQ((W - w1 - K.CELL_PAD + 1) * 1000 - 1, a2);
      s = Math.min(kdQ(t * 6, 10), sH, sW);
      while (s >= kdQ(t, 2) &&
             !(w1 + Math.max(kdQ(s * a2, 1000) + K.CELL_PAD, K.IN_CAP_W) <= W &&
               2 * (f.labSz + 4 + s) + 6 <= room)) s--;
      if (s >= kdQ(t, 2)) { c1 = t; cs = s; }
    }
  }
  if (c1) {
    s1 = Math.max(20, kdQ(c1 * pct, 100));
    s = kdQ(cs * s1, c1);
    wR = Math.max(kdQ(s * a2, 1000) + K.CELL_PAD, K.IN_CAP_W);
    stackH = 2 * (f.labSz + 4 + s) + 6;
    f.inCol = true; f.inValSz1 = s1; f.inValSz = s;
    var base = colTop + stackH + Math.max(0, kdQ(bot - colTop - stackH, 2));
    f.inValY = base - s1;
    f.inVal2Y = base - stackH + f.labSz + 4;
    f.inVal3Y = base - s;
    var n1 = kdQ(s1 * a1, 1000) + K.CELL_PAD;
    f.inW1Pm = kdQ(n1 * 1000, Math.max(1, n1 + wR));
    return;
  }
  var others = 0;
  for (i = 1; i < m; i++) others += inp.inAdv[i] || 1000;
  s1 = m === 1 ? kdQ((W - K.CELL_PAD) * 1000, a1)
               : kdQ((W - K.CELL_PAD * m) * 1000, a1 + kdQ(others * 6, 10));
  s1 = Math.min(s1, ah, cap);
  s1 = Math.max(s1, Math.min(52, ah));
  while (m > 1 && s1 > 30 && kdFlowInNeed(s1, a1, inp.inAdv, m) > W) s1--;
  s1 = Math.max(20, kdQ(s1 * pct, 100));
  f.inValSz1 = s1; f.inValSz = kdQ(s1 * 6, 10);
  f.inValY = top + Math.max(0, kdQ(ah - s1, 2));
  f.inVal2Y = f.inVal3Y = f.inValY + f.inValSz1 - f.inValSz;
  if (m > 1) {
    var need1 = kdQ(f.inValSz1 * a1, 1000) + K.CELL_PAD;
    var needO = kdFlowInNeed(f.inValSz1, a1, inp.inAdv, m) - need1;
    f.inW1Pm = kdQ(need1 * 1000, Math.max(1, need1 + needO));
  }
}

function kdFlowTop(inp, T, f) {
  var K = KDF;
  f.topBot = K.TOP_Y + T;
  var g = 1000 + kdQ((K.GROW_MAX - 1000) * (T - K.TOP_MIN), K.TOP_GROWN - K.TOP_MIN);
  g = Math.max(1000, Math.min(K.GROW_MAX, g));
  kdFlowType(g, f);
  f.heroY = K.HERO_Y;
  var bot = f.topBot - 8;
  kdFlowOutdoor(inp, bot, f);
  kdFlowClockSizes(Math.min(g, K.GROW_CLOCK), f);
  f.inRuleY = inp.clock ? K.CL_Y + f.clH + 1
                        : K.TOP_Y - 10 - kdQ(Math.max(0, g - 1000) * 4, K.GROW_MAX - 1000);
  kdFlowIndoor(inp, bot, f);
  f.sepH = f.colLW > K.COL_L ? 0 : T - 10;
  return f;
}

function kdFlowSameType(a, b) {
  return a.heroSz === b.heroSz && a.bigSz === b.bigSz && a.clSize === b.clSize && a.labSz === b.labSz &&
         a.gridValSz === b.gridValSz && a.gridRows.length === b.gridRows.length &&
         a.inValSz1 === b.inValSz1 && a.inStack === b.inStack && a.inCol === b.inCol;
}

// The landscape page, 800 x 600: kdFlowLand() in KindleFlow.h.
function kdFlowLand(inp, footY, f) {
  var K = KDF, X0 = 18, X1 = K.LAND_X1, i;
  f.land = true; f.pageW = 800; f.pageH = 600;
  f.footY = footY; f.statX = 800 - 204;
  kdFlowClockSizes(K.LAND_CLOCK, f);
  var row = inp.clock || inp.week;
  var rowH = inp.clock ? f.clH + 7 : K.LAND_ROW_W + 4, rowBot = K.TOP_Y + rowH;
  f.topRowY = row ? rowBot : 0;
  f.clY = K.TOP_Y + 4; f.clW = K.COL_R + 12;
  f.clX = inp.week ? X0 : kdQ(800 - f.clW, 2);
  f.wkX = inp.clock ? X0 + K.LAND_COL : X0;
  f.wkCellW = kdQ(X1 - f.wkX, 7);
  f.wkHdgY = K.TOP_Y + kdQ(rowH - K.LAND_ROW_W, 2);
  f.wkY = f.wkHdgY + 19;
  f.wkRule = false;
  f.wkRuleY = f.footY;
  var midTop = row ? rowBot + 8 : K.TOP_Y;
  f.rule3Y = inp.forecast ? footY - K.FC_H : footY;
  var midBot = f.rule3Y;
  f.topBot = midBot;
  f.colLX = X0; f.colLW = inp.chart ? K.LAND_COL : X1 - X0;
  f.sepX = K.LAND_SEP; f.sepY = midTop; f.sepH = inp.chart ? midBot - 8 - midTop : 0;
  f.groupY = midTop; f.heroY = midTop + 18;
  f.battX = f.colLX + f.colLW - 48; f.battY = midTop - 2;
  f.inX = f.colLX; f.inW = f.colLW;
  f.inRuleY = inp.nIn ? midBot - K.IN_H : midBot;
  var outBot = f.inRuleY - 8, n = Math.min(6, inp.nGrid);
  var pick = -1, bestG = K.LAND_GROW_MIN, bestV = -1;
  for (var g = K.GROW_MAX; g >= K.LAND_GROW_MIN; g -= 20) {
    kdFlowType(g, f);
    kdFlowOutdoor(inp, outBot, f);
    var ok = n ? f.gridValSz >= kdQ((f.gridRows[0] >= 3 ? 27 : 34) * kdPct(inp.outPct), 100)
               : f.subY + (inp.sub ? f.subSz : 0) <= outBot;
    if (ok) { pick = g; break; }
    if (n && f.gridValSz >= bestV) { bestV = f.gridValSz; bestG = g; }
  }
  if (pick < 0) pick = bestG;
  kdFlowType(pick, f);
  kdFlowOutdoor(inp, outBot, f);
  kdFlowIndoor(inp, midBot - 8, f);
  f.rule2X = K.LAND_SEP + 10; f.rule2W = 0; f.labChartX = f.rule2X;
  f.grX = K.LAND_SEP + 12; f.grW = X1 - 2 - f.grX;
  f.keyInX = f.grX + f.grW - 100; f.keyBand = false;
  if (inp.chart) {
    f.rule2Y = midTop - 6;
    f.grY = midTop + 20;
    f.grH = midBot - K.CHART_BELOW - 4 - f.grY;
  } else {
    f.rule2Y = f.grY = f.rule3Y;
    f.grH = 0;
  }
  f.olN = 5; f.olX = [];
  for (i = 0; i < 5; i++) f.olX.push(X0 + 308 + K.OL_PITCH * i);
}

function kdFlowUpright(inp, f) {
  var K = KDF;
  f.land = false; f.pageW = 600; f.pageH = 800;
  f.groupY = K.TOP_Y; f.colLX = 18;
  f.colLW = !inp.clock && !inp.nIn ? 564 : K.COL_L;
  f.inX = 318; f.inW = 264; f.sepX = 300; f.sepY = K.TOP_Y;
  f.clX = 318; f.clY = K.CL_Y; f.clW = 264; f.topRowY = 0;
  f.rule2X = 18; f.rule2W = 564; f.labChartX = 18;
  f.grX = 20; f.grW = 560; f.keyInX = 470; f.keyBand = true;
  f.olN = 3; f.olX = [320, 410, 500, 0, 0];
  f.wkX = 18; f.wkCellW = 81; f.wkRule = true;
  f.footY = K.FOOT_Y; f.statX = 396;
  f.battX = f.colLX + f.colLW - 48; f.battY = 18;
  f.headW = f.colLW;
}

// The wall page, 600 x 800: kdFlowWall() in KindleFlow.h.
function kdFlowIndoorV(inp, top, bot, f) {
  var K = KDF, i;
  f.inVcol = true; f.inCol = false; f.inStack = false; f.inW1Pm = 1000;
  f.inValSz1 = f.inValSz = 0;
  f.inLabY = top;
  f.inValY = f.inVal2Y = f.inVal3Y = top + f.labSz + 8;
  var m = Math.min(3, inp.nIn);
  if (m === 0) return;
  var W = f.inW - K.CELL_PAD, a1 = inp.inAdv[0] || 1000, aR = 0;
  for (i = 1; i < m; i++) aR = Math.max(aR, inp.inAdv[i] || 1000);
  var head = f.labSz + 8, per = K.IN_V_GAP + f.labSz + 4, room = bot - top;
  var s1 = Math.min(f.heroSz, kdQ(W * 1000, a1));
  if (aR) s1 = Math.min(s1, kdQ(kdQ(W * 1000, aR) * 10, 7));
  while (s1 > 20 && head + s1 + (m - 1) * (per + kdQ(s1 * 7, 10)) > room) s1--;
  s1 = Math.max(20, kdQ(s1 * kdPct(inp.inPct), 100));
  var s = kdQ(s1 * 7, 10), need = head + s1 + (m - 1) * (per + s);
  f.inLabY = top + Math.max(0, kdQ(room - need, 2));
  f.inValY = f.inLabY + head;
  f.inVal2Y = f.inValY + s1 + per;
  f.inVal3Y = f.inVal2Y + s + per;
  f.inValSz1 = s1; f.inValSz = s;
}

function kdFlowWall(inp, f) {
  var K = KDF, X0 = 18, X1 = K.WALL_X1, i;
  f.wall = true; f.chart = false; f.week = false;
  f.olN = 0; f.olX = [0, 0, 0, 0, 0];
  f.wkY = 0; f.wkHdgY = 0;
  f.labSz = K.WALL_LAB;
  f.groupY = K.TOP_Y; f.heroY = K.TOP_Y + f.labSz + 8;
  f.colLX = X0; f.colLW = K.WALL_W; f.headW = K.WALL_W;
  f.heroSz = K.WALL_HERO; f.bigSz = K.WALL_BIG; f.headGap = K.WALL_HEAD_GAP; f.slashW = K.WALL_SLASH_W;
  f.subSz = K.WALL_SUB;
  kdFlowHeadFit(inp, f);
  f.grow = kdQ(f.heroSz * 1000, 88);
  f.subY = f.heroY + K.WALL_HERO + 4;
  f.heroY = f.heroY + K.WALL_HERO - f.heroSz;
  f.headRuleY = inp.sub ? f.subY + f.subSz + 12 : f.subY + 4;
  f.battX = X0 + K.WALL_W - 48; f.battY = 18;
  var band = inp.clock || inp.forecast;
  f.rule3Y = band ? K.FOOT_Y - K.WALL_BAND : K.FOOT_Y;
  f.rule2Y = f.rule3Y; f.rule2W = 0; f.grY = f.rule3Y; f.grH = 0;
  f.wkRuleY = K.FOOT_Y;
  var midTop = f.headRuleY + 14, midBot = f.rule3Y - 12;
  f.topBot = f.rule3Y;
  var both = inp.nGrid > 0 && inp.nIn > 0;
  f.colLW = both ? K.WALL_COL : K.WALL_W;
  // One arrangement per count: kdFlowWall() in KindleFlow.h.
  var nG = Math.min(6, inp.nGrid);
  kdFlowGrid(inp, midTop, midBot, f, nG <= 2 ? nG : kdQ(nG + 1, 2));
  f.inX = inp.nGrid > 0 ? K.WALL_RX : X0;
  f.inW = inp.nGrid > 0 ? X1 - K.WALL_RX : K.WALL_W;
  f.inRuleY = midTop;
  kdFlowIndoorV(inp, midTop, midBot, f);
  f.sepX = K.WALL_SEP; f.sepY = midTop; f.sepH = both ? midBot - midTop : 0;
  var beside = inp.clock && inp.forecast;
  kdFlowClockSizes(beside ? K.WALL_CLOCK : K.WALL_CLOCK_1, f);
  var clIn = beside ? 0 : Math.max(0, kdQ(K.WALL_W - kdQ(f.clSize * 2740, 1000), 2));
  f.clX = X0 + clIn;
  f.clW = (beside ? K.WALL_COL : K.WALL_W) - 2 * clIn;
  f.clY = f.rule3Y + Math.max(0, kdQ(K.WALL_BAND - f.clH, 2));
  f.sep2X = K.WALL_SEP; f.sep2Y = f.rule3Y + 12; f.sep2H = beside ? K.WALL_BAND - 24 : 0;
  var fx = inp.clock ? K.WALL_RX : X0, fw = X1 - fx;
  var I = K.WALL_FC_ICON;
  f.labFcX = fx; f.labFcY = f.rule3Y + 10;
  f.fcTextX = fx; f.fcTextY = f.labFcY; f.fcTextW = fw; f.fcTextSz = K.WALL_FC_TEXT;
  f.fcIconX = fx; f.fcIconY = f.rule3Y + 10 + K.WALL_FC_TEXT + 6;
  f.fcWindSz = K.WALL_FC_WIND; f.fcWindX = fx + I + 8;
  f.fcWindY = f.fcIconY + kdQ(I - 3 * K.WALL_FC_WIND - 2 * 6, 2);
  f.fcTempX = fx; f.fcTempY = f.fcIconY + I + 4;
  f.fcTempSz = Math.min(kdWallFcTempMax(f), kdQ(fw * 1000, K.FC_TEMP_ADV));
}

// kdWallFcTempMax() in KindleFlow.h: the most the high and low can be.
function kdWallFcTempMax(f) {
  return Math.min(KDF.WALL_FC_TEMP, f.rule3Y + KDF.WALL_BAND - 4 - f.fcTempY);
}

// The forecast's current conditions where the layout file has them.
function kdFlowFcDesk(f) {
  f.wall = false; f.headRuleY = 0; f.inVcol = false; f.sep2X = f.sep2Y = f.sep2H = 0;
  f.labFcX = 18; f.labFcY = f.rule3Y + 6;
  f.fcIconX = 18; f.fcIconY = f.rule3Y + 28;
  f.fcTextX = 78; f.fcTextY = f.rule3Y + 28; f.fcTextW = 0; f.fcTextSz = 31;
  f.fcTempX = 78; f.fcTempY = f.rule3Y + 62; f.fcTempSz = 33;
  f.fcWindX = 78; f.fcWindY = f.rule3Y + 100; f.fcWindSz = 17;
}

// inp: { chart, forecast, week, clock, land, sub, nGrid, gridAdv[], nIn, inAdv[] }
function kdFlowComputeAt(inp, footY) {
  var K = KDF, f = { chart:!!inp.chart, forecast:!!inp.forecast, week:!!inp.week,
                     clock:inp.clock !== false };
  inp.clock = inp.clock !== false;
  if (inp.land) { kdFlowLand(inp, footY, f); f.headW = f.colLW; kdFlowFcDesk(f); return f; }
  kdFlowUpright(inp, f);
  if (inp.wall) {
    f.inVcol = false; f.sep2X = f.sep2Y = f.sep2H = 0;
    kdFlowWall(inp, f);
    return f;
  }
  f.wkRuleY = inp.week ? K.FOOT_Y - K.WEEK_H : K.FOOT_Y;
  f.wkHdgY = f.wkRuleY + 5;
  f.wkY = f.wkRuleY + 24;
  var below = f.wkRuleY - (inp.forecast ? K.FC_H : 0);
  var avail = below - K.TOP_Y - (inp.chart ? K.CHART_ABOVE + K.CHART_BELOW : 0);
  var T = Math.max(K.TOP_MIN, inp.chart ? avail - K.CHART_MIN : avail);
  kdFlowTop(inp, T, f);
  if (inp.chart) {
    for (var t = K.TOP_MIN; t < T; t++) {
      if (kdFlowSameType(kdFlowTop(inp, t, { colLW:f.colLW, inW:f.inW }), f)) { T = t; break; }
    }
    kdFlowTop(inp, T, f);
    f.rule2Y = f.topBot;
    f.grY = f.rule2Y + K.CHART_ABOVE;
    f.grH = below - K.CHART_BELOW - f.grY;
    f.rule3Y = below;
  } else {
    f.rule2Y = f.rule3Y = f.grY = f.topBot;
    f.grH = 0;
  }
  kdFlowFcDesk(f);
  return f;
}

function kdFlowCompute(inp) { return kdFlowComputeAt(inp, KDF.LAND_FOOT_Y); }

// Whether the page the preview draws has a forecast band. `auto` is not an
// answer — it is the collector deciding, minute by minute, and the page cannot
// know today's; it draws the ordinary page and says so under the control.
function kdPvForecast() {
  return kdVal("kd-layout", "0") !== "2";
}

// The wall page, which only the upright page draws — kdWallFor().
function kdPvWall() {
  var rot = kdPvRot();
  return kdVal("kd-page", "0") === "1" && rot !== 90 && rot !== 270;
}

// What the collector would work the layout out from, read off the form.
function kdFlowInput(show) {
  var rot = kdPvRot();
  var inp = { chart:!!(show & 0x0020), week:!!(show & 0x0040),
              forecast:kdPvForecast(), sub:!!(show & 0x0008),
              clock:!!(show & 0x0100), land:rot === 90 || rot === 270,
              wall:kdPvWall(),
              nGrid:0, gridAdv:[], nIn:0, inAdv:[], grid:[], inside:[],
              outPct:kdVal("kd-outsz", "100") | 0, inPct:kdVal("kd-insz", "100") | 0 };
  function adv(key, firstIn) {
    var z = kdSlot(key), v = kdPvValue(z), u = kdPvUnit(z);
    if (v === "") return 0;
    var arrow = !!(z.flags & kdFlags.trend) && !!(show & 0x0004) && z.metric === "pressure";
    if (inp.wall && key.charAt(0) === "g") {
      // The wall page's grid: unit and arrow on the caption's line.
      if (kdPvUnitToCaption(u)) u = "";
      arrow = false;
    }
    return firstIn ? kdFlowFirstInAdvance(z.metric, v, u, arrow)
                   : kdFlowWorstAdvance(z.metric, v, u, arrow);
  }
  // The headline and the value beside it by what they print, and the value
  // also by the two figures it is sized for, as the collector measures them
  // for kdFlowHeadFit().
  function head(key, sized) {
    var z = kdSlot(key), v = kdPvValue(z);
    if (v === "") return 0;
    var arrow = !!(z.flags & kdFlags.trend) && !!(show & 0x0004) && z.metric === "pressure";
    return sized ? kdFlowPairAdvance(z.metric, v, kdPvUnit(z), arrow)
                 : kdFlowFieldAdvance(v, kdPvUnit(z), arrow);
  }
  var i, a;
  inp.heroAdv = head("hero");
  inp.bigAdv = (show & 0x0001) ? head("big") : 0;
  inp.bigFitAdv = (show & 0x0001) ? head("big", true) : 0;
  if (show & 0x0002) {
    for (i = 1; i <= 6; i++) {
      if ((a = adv("g" + i))) { inp.grid.push("g" + i); inp.gridAdv.push(a); }
    }
  }
  if (show & 0x0010) {
    for (i = 1; i <= 3; i++) {
      // The first one in by kdFlowFirstInAdvance(), as the collector does.
      if ((a = adv("in" + i, inp.inside.length === 0))) { inp.inside.push("in" + i); inp.inAdv.push(a); }
    }
  }
  inp.nGrid = inp.grid.length;
  inp.nIn = inp.inside.length;
  return inp;
}

// The layout the preview draws, with the places that are in it.
function kdShape() {
  var show = kdLoaded ? kdMaskOf(KD_SHOW, "kd-s-") : kdShowInit;
  var inp = kdFlowInput(show), f = kdFlowCompute(inp);
  f.grid = inp.grid;
  f.inside = inp.inside;
  return f;
}

// Where each region's hit target goes on this layout, [x, y, w, h]. THEY MUST
// NOT OVERLAP (see KD_ZONES), and on the ordinary page they are exactly the
// rectangles that table used to carry. A region switched off keeps a thin
// target where it would start, so it can still be opened and switched back
// on, without covering what took its room.
function kdPvBoxes(L) {
  var g = L.grow - 1000, b = {};
  if (L.land) return kdPvBoxesLand(L);
  if (L.wall) return kdPvBoxesWall(L);
  var heroW = 136 + kdQ(g * 16, 180), bigX = 12 + heroW;
  b.hero  = [10, 12, heroW, L.subY - 16];
  // Down to the line under the headline and no further: a headline sized
  // for "-00.0°" is smaller, and that line comes up under it.
  var bigY = 40 + kdQ(g * 8, 180);
  b.big   = [bigX, bigY, 294 - bigX, Math.min(64 + kdQ(g * 16, 180), L.subY - 4 - bigY)];
  b.sub   = [10, L.subY - 2, 284, L.subSz + 7];
  var gy = L.subY + L.subSz + 7;
  b.grid  = [10, gy, 284, L.topBot - 8 - gy];
  // Without the clock the indoor row starts at the top of the column, and the
  // clock keeps a thin target above it so it can be switched back on.
  if (L.clock) {
    b.clock = [314, 20, 272, L.inRuleY - 22];
    b.inrow = [314, L.inRuleY + 2, 272, L.topBot - 8 - (L.inRuleY + 2)];
  } else {
    b.clock = [314, 8, 272, 6];
    b.inrow = [314, 16, 272, L.topBot - 24];
  }
  b.chart = L.chart ? [8, L.rule2Y, 584, L.rule3Y - L.rule2Y - 10]
                    : [8, L.rule2Y - 6, 584, 6];
  if (L.forecast) b.fc = [8, L.rule3Y, 584, 118];
  b.week  = L.week ? [10, L.wkRuleY - 2, 580, 84] : [10, 758, 580, 6];
  b.batt  = [L.battX - 6, 12, 30, 26];
  return b;
}

// The same on its side, 800 x 600: the top row, the readings beside the
// chart, the band. See kdFlowLand().
function kdPvBoxesLand(L) {
  var b = {}, top = L.topRowY || 20, heroW = Math.min(L.colLW - 60, 160);
  b.hero  = [10, L.groupY - 8, heroW, L.subY - L.groupY + 4];
  b.big   = [14 + heroW, L.heroY, Math.max(20, L.colLW - heroW - 8), L.heroSz];
  b.sub   = [10, L.subY - 2, L.colLW + 6, L.subSz + 7];
  var gy = L.subY + L.subSz + 7;
  b.grid  = [10, gy, L.colLW + 6, Math.max(6, L.inRuleY - 8 - gy)];
  b.inrow = [10, L.inRuleY + 2, L.colLW + 6, Math.max(6, L.rule3Y - 10 - L.inRuleY)];
  b.clock = L.clock ? [L.clX - 6, 12, L.clW + 8, top - 16] : [10, 4, 290, 6];
  b.week  = L.week ? [L.wkX - 4, 12, 786 - L.wkX, top - 16] : [310, 4, 480, 6];
  b.chart = L.chart ? [L.sepX + 4, L.groupY - 8, 790 - L.sepX - 8, L.rule3Y - L.groupY]
                    : [310, L.rule3Y - 8, 480, 6];
  if (L.forecast) b.fc = [8, L.rule3Y, 784, 118];
  b.batt  = [L.battX - 6, L.battY - 6, 30, 26];
  return b;
}

// The wall page: the headline's row, the grid and the indoor column under it,
// the clock and the forecast in the band at the foot. No chart and no week
// strip — the page draws neither, whatever their switches say, so there is
// nothing for a target to stand on.
function kdPvBoxesWall(L) {
  var b = {}, heroW = Math.min(360, Math.max(120, L.headW - 200));
  var band = L.rule3Y < L.footY, midTop = L.headRuleY + 4, midH = L.rule3Y - 8 - midTop;
  b.hero  = [10, L.groupY - 8, heroW, L.subY - L.groupY + 4];
  b.big   = [14 + heroW, L.heroY, 582 - heroW - 10, L.subY - 4 - L.heroY];
  b.sub   = [10, L.subY - 2, 580, L.headRuleY - L.subY];
  b.grid  = [10, midTop, (L.sepH > 0 ? L.sepX - 10 : 580) - 4, midH];
  b.inrow = L.sepH > 0 ? [L.sepX + 4, midTop, 586 - L.sepX - 4, midH]
                       : (L.inValSz1 ? [10, midTop, 580, midH] : [L.sepX + 4, midTop, 200, 6]);
  if (L.inValSz1 && !L.sepH) b.grid = [10, midTop, 580, 6];
  if (band) {
    var split = L.sep2H > 0 ? L.sep2X : (L.clock ? 590 : 10);
    b.clock = L.clock ? [10, L.rule3Y + 4, split - 14, L.footY - L.rule3Y - 8]
                      : [10, L.rule3Y + 4, 6, 6];
    if (L.forecast) b.fc = [L.clock ? split + 4 : 10, L.rule3Y + 4,
                            L.clock ? 586 - split - 4 : 580, L.footY - L.rule3Y - 8];
  } else {
    b.clock = [10, L.footY - 10, 6, 6];
  }
  b.batt  = [L.battX - 6, 12, 30, 26];
  // The badge sits on the headline's caption line; the headline's target
  // stops short of it.
  return b;
}

// The page's rotation on the form, in degrees.
function kdPvRot() { return kdVal("kd-rot", "0") | 0; }

// Days between the Kindle setting its clock from the collector's: the select,
// or the number beside it under "Every … days". 0 is never.
function kdCsyncDays() {
  var v = kdVal("kd-csync", "1");
  if (v !== "c") return v | 0;
  var n = parseInt(kdVal("kd-csync-days", ""), 10);
  if (!(n >= 1)) return 1;
  return n > 60 ? 60 : n;
}

function kdCsyncSet(days) {
  days = (days === undefined || days === null) ? 1 : (days | 0);
  var preset = (days === 0 || days === 1 || days === 2 || days === 7);
  kdSet("kd-csync", preset ? days : "c");
  kdSet("kd-csync-days", preset ? "" : days);
  kdCsyncRender();
}

function kdCsyncRender() {
  var n = document.getElementById("kd-csync-days");
  if (!n) return;
  n.hidden = kdVal("kd-csync", "1") !== "c";
  // The number the page will save, in the box: a 90 typed past the max, or
  // an empty box, shows what it became rather than quietly saving 1.
  if (!n.hidden && String(kdCsyncDays()) !== n.value) n.value = kdCsyncDays();
}

function kdRenderPreview() {
  var el = document.getElementById("kd-panel");
  if (!el) return;
  var show = kdMaskOf(KD_SHOW, "kd-s-"), bold = kdMaskOf(KD_BOLD, "kd-b-");
  var capB = !!(bold & 0x0100), unitB = !!(bold & 0x0020);
  var L = kdShape();
  var h = "", i, z, v, u, x, ux, usz;
  var X = L.colLX, W = L.pageW, RW = W - 36;
  // The wall page sets its captions and the line under the headline in black.
  var capInk = L.wall ? "#000000" : "#777777", HW = L.headW || L.colLW;
  var valB = !!L.wall;

  // ── Left column: the headline, its line, its grid ──
  z = kdSlot("hero");
  h += kdPvPlate(z, X - 6, L.groupY - 6, HW + 12,
                 (L.headRuleY ? L.headRuleY - 4 : L.subY + L.subSz + 6) - L.groupY + 6);
  // The wall page's outdoor line behind the headline, on its plate: the
  // chart's switch on a page with no chart — appendHeroLine() and
  // graph.bmp?line=1.
  if (L.wall && (show & 0x0020)) {
    h += kdPvLine(X, L.heroY, HW, L.subY - L.heroY, 5);
  }
  h += kdT(X, L.groupY, L.labSz, kdGroups.out || kdGroupPh.out, { ink:capInk, bold:capB });
  v = kdPvValue(z);
  u = kdPvUnit(z);
  usz = Math.round(L.heroSz * 0.34);
  // Nothing beside the headline: it is centred in its column, and the line
  // under it with it — as the page and the panel draw it.
  var zb = kdSlot("big"), lone = !((show & 0x0001) && kdPvValue(zb));
  var hx = lone ? X + Math.max(0, kdQ(HW - kdTw(v || "—", L.heroSz) - kdTw(u, usz), 2)) : X;
  h += kdT(hx, L.heroY, L.heroSz, v || "—",
           { bold:valB || (z.flags & kdFlags.bold) || (bold & 0x0001), ink:kdPvInk(z.ink),
             heavy:!!(z.flags & kdFlags.heavy) });
  x = hx + kdTw(v || "—", L.heroSz);
  // The unit and the second value hang off the headline's size rather than
  // carrying coordinates of their own: they sit on its baseline, and a table
  // with three numbers that must move together is a table two of them can be
  // forgotten in.
  h += kdT(x, L.heroY + 6 + Math.round((L.heroSz - 88) / 4), usz, u,
           { ink:"#444444", bold:unitB });
  x += kdTw(u, usz);

  if (show & 0x0001) {
    z = kdSlot("big"); v = kdPvValue(z);
    if (v) {
      var by = L.heroY + 18 + Math.round((L.heroSz - 88) / 2);
      x += L.headGap;
      h += kdT(x, by, L.bigSz, "/", { ink:L.wall ? "#000000" : "#aaaaaa" });
      x += L.wall ? L.slashW : kdTw("/", L.bigSz) + 6;
      h += kdT(x, by, L.bigSz, v,
               { bold:valB || (z.flags & kdFlags.bold) || (bold & 0x0002), ink:kdPvInk(z.ink),
                 heavy:!!(z.flags & kdFlags.heavy) });
      h += kdT(x + kdTw(v, L.bigSz), by + 6, Math.round(L.bigSz * 0.42),
               kdPvUnit(z), { ink:"#444444", bold:unitB });
    }
  }
  var sub = kdPvW("-2.4 to 15.3°  ·  3 min", "-2.4 до 15.3°  ·  3 мин");
  if (show & 0x0008) {
    h += kdT(lone ? X + Math.max(0, kdQ(HW - kdTw(sub, L.subSz), 2)) : X,
             L.subY, L.subSz, sub, { ink:capInk });
  }
  kdPvPlateEnd();
  // The wall page's rule under the headline's row, across the page.
  if (L.headRuleY) h += kdRl(18, L.headRuleY, RW, 1);

  if (L.grid.length) {
    // The rows the layout chose — two side by side or one under the other,
    // whichever sets them larger — each centred in its share of the height.
    var rows = [], at = 0;
    for (var r0 = 0; r0 < L.gridRows.length; r0++) {
      rows.push(L.grid.slice(at, at + L.gridRows[r0]));
      at += L.gridRows[r0];
    }
    for (var r = 0; r < rows.length; r++) {
      var cw = Math.floor(L.colLW / rows[r].length), gy = L.gridY + r * L.gridRowH;
      var vs = L.gridValSz, cellH = L.labSz + 4 + vs;
      // The wall page's hairlines between the places — appendWallBody().
      if (L.wall) {
        if (r) h += kdRl(X, gy - kdQ(L.gridRowH - cellH, 2), L.colLW - 8, 1);
        for (i = 1; i < rows[r].length; i++) h += kdRl(X + i * cw - 8, gy - 2, 1, cellH + 4);
      }
      for (i = 0; i < rows[r].length; i++) {
        z = kdSlot(rows[r][i]); x = X + i * cw; v = kdPvValue(z);
        u = kdPvUnit(z);
        var cap = kdPvCaption(z), lx = x;
        if (L.wall && kdPvUnitToCaption(u)) { cap += " / " + u; u = ""; }
        var tend = (z.flags & kdFlags.trend) && (show & 0x0004) && z.metric === "pressure";
        if (L.wall && tend) { cap += " ↘"; tend = false; }
        usz = Math.round(vs * (u === "°" ? 0.34 : 0.42));
        // A row of one is centred in the column, caption and value each, and
        // every cell is on the wall page.
        if (rows[r].length === 1 || L.wall) {
          lx = x + Math.max(0, kdQ(cw - kdTw(cap, L.labSz), 2));
          x += Math.max(0, kdQ(cw - kdTw(v, vs) - kdTw(u, usz), 2));
        }
        h += kdPvPlate(z, X + i * cw - 6, gy - 6, cw - 6, L.labSz + 4 + vs + 12);
        // The place's own 24 h line behind its figures, on its plate —
        // appendCell().
        if (L.wall && (z.flags & kdFlags.line)) {
          h += kdPvLine(X + i * cw, gy + L.labSz + 4, cw - 14, vs, 4);
        }
        h += kdT(lx, gy, L.labSz, cap, { ink:capInk, bold:capB });
        h += kdT(x, gy + L.labSz + 6, vs, v,
                 { bold:valB || (z.flags & kdFlags.bold) || (bold & 0x0004), ink:kdPvInk(z.ink),
                   heavy:!!(z.flags & kdFlags.heavy) });
        ux = x + kdTw(v, vs) + (u === "°" || u === "%" ? 0 : 3);
        var uy = gy + L.labSz + 10;
        h += kdT(ux, uy, usz, u, { ink:"#444444", bold:unitB });
        if (tend) {
          h += kdT(ux + kdTw(u, usz) + 4, uy, 16, "↘", { ink:"#444444" });
        }
        kdPvPlateEnd();
      }
    }
  }
  if (show & 0x0080) h += kdBox(L.battX, L.battY, 22, 22, "kd-pl dk");

  // The hairline between the columns
  if (L.sepH > 0) h += kdRl(L.sepX, L.sepY, 1, L.sepH);

  // ── The clock: the right column's top upright, the top row's left on its side ──
  var cs = kdVal("kd-clock", "0") | 0, cb = !!(bold & 0x0008);
  var cx = L.clX, cy = L.clY;
  if (!L.clock) {
    // Switched off: nothing drawn, and upright the indoor row moves up.
  } else if (cs === 1) {
    h += kdBox(cx, cy, L.clW, L.clH, "kd-pl dk");
    h += "<i style='left:" + (cx + 22) + "px;top:" + (cy + Math.round(L.clH * 0.19)) +
         "px;font-size:" + L.clBoxed + "px;color:#ffffff;font-weight:" +
         (cb ? 600 : 400) + "'>" + kdEsc(kdPvClock()) + "</i>";
  } else if (cs === 2) {
    h += kdBox(cx, cy, L.clW, 1, "kd-rl");
    h += kdT(cx + 22, cy + Math.round(L.clH * 0.21), L.clRuled, kdPvClock(),
             { bold:cb, ls:2 });
  } else if (cs === 3) {
    h += kdT(cx, cy, L.clDated, kdPvClock(), { bold:cb });
    h += kdT(cx, cy + L.clDated + 2 * L.clDateGap, L.clDateSz, kdPvDate(), { ink:"#444444" });
  } else {
    h += kdT(cx, cy, L.clSize, kdPvClock(), { bold:cb });
  }

  // ── The indoor row: under the clock upright, under the outdoor grid on its side ──
  var ilive = L.inside, IX = L.inX, IW = L.inW;
  if (ilive.length) {
    if ((L.clock || L.land) && !L.wall) h += kdRl(IX, L.inRuleY, IW, 1, true);
    h += kdT(IX, L.inLabY, L.labSz, kdGroups["in"] || kdGroupPh["in"],
             { ink:capInk, bold:capB });
    // The first field's share is what it needs to be set larger, not a
    // fixed fraction; or it has a line of its own and the others share the
    // one under it.
    var w1 = L.inStack ? 0 : Math.round(IW * L.inW1Pm / 1000);
    var cw2 = ilive.length > 1 ? Math.floor((IW - w1) / (ilive.length - 1)) : IW;
    // Three, upright, are two columns: the other two one above the other
    // beside the first, the lower one on its bottom line.
    for (i = 0; i < ilive.length; i++) {
      z = kdSlot(ilive[i]);
      var big = i === 0, ivs = big ? L.inValSz1 : L.inValSz;
      var iy = big ? L.inValY : ((L.inCol || L.inVcol) && i === 2 ? L.inVal3Y : L.inVal2Y);
      // On the wall page, one under the other at the column's edge.
      x = big || L.inVcol ? IX : (L.inCol ? IX + w1 : IX + w1 + (i - 1) * cw2);
      v = kdPvValue(z);
      var px = x;
      // Alone, it stands in the middle of the column; on the wall page every
      // value does, under a caption at the column's left edge.
      if (ilive.length === 1 || (L.wall && L.inVcol)) {
        var fw = kdTw(v, ivs) + kdTw(kdPvUnit(z), Math.round(ivs * (kdPvUnit(z) === "°" ? 0.34 : 0.42)));
        if (fw < IW) x = IX + Math.floor((IW - fw) / 2);
      }
      var ptop = big ? iy - 6 : iy - L.labSz - 10;
      // The plate as the panel lays it (update_dash.sh): the column's width
      // in a column or alone, the first place's share beside the others.
      h += kdPvPlate(z, px - 6, ptop,
                     L.inVcol || (big && L.inStack) || ilive.length === 1 ? IW
                       : (big ? w1 : (L.inCol ? IW - w1 : cw2)),
                     iy + ivs + 6 - ptop);
      if (!big) h += kdT(px, iy - L.labSz - 4, L.labSz, kdPvCaption(z),
                         { ink:capInk, bold:capB });
      h += kdT(x, iy, ivs, v,
               { bold:valB || (z.flags & kdFlags.bold) || (bold & 0x0010), ink:kdPvInk(z.ink),
                 heavy:!!(z.flags & kdFlags.heavy) });
      u = kdPvUnit(z);
      usz = Math.round(ivs * (u === "°" ? 0.34 : 0.42));
      h += kdT(x + kdTw(v, ivs), iy + (big ? 16 : 9), usz, u,
               { ink:"#444444", bold:unitB });
      kdPvPlateEnd();
    }
  }

  // ── The chart: under the readings upright, beside them on its side ──
  if (L.rule2W > 0) h += kdRl(L.rule2X, L.rule2Y, L.rule2W, 1);
  if (L.chart) {
    h += kdT(L.labChartX, L.rule2Y + 6, L.labSz, kdPvW("LAST 24 HOURS", "ПОСЛЕДНИТЕ 24 ЧАСА"), { ink:"#777777", bold:capB });
    h += kdBox(L.grX, L.grY, L.grW, L.grH, "kd-pl");
    for (i = 1; i < 4; i++) h += kdBox(L.grX, L.grY + Math.round(i * L.grH / 4), L.grW, 1, "kd-rl soft");
    h += "<svg style='left:" + L.grX + "px;top:" + L.grY +
         "px;width:" + L.grW + "px;height:" + L.grH + "px' viewBox='0 0 560 220'" +
         " preserveAspectRatio='none' aria-hidden='true'>" +
         "<polyline points='0,150 70,140 140,158 210,120 280,96 350,110 420,74 490,88 560,66'" +
         " fill='none' stroke='#111111' stroke-width='3'/>" +
         "<polyline points='0,60 70,62 140,58 210,64 280,60 350,56 420,62 490,58 560,60'" +
         " fill='none' stroke='#777777' stroke-width='2' stroke-dasharray='7 5'/></svg>";
    // The key names the line the reader chose, as /kindle/data does.
    var ca = +kdVal("kd-cha", "0"), cz = kdZones[KD_CHART_PLACES[ca - 1]] || {};
    h += kdT(L.grX, L.grY + L.grH + 2, 15,
             (ca && cz.sensor && cz.metric) ? (cz.label || cz.shown || cz.metric) : kdPvW("outside mean", "средно навън"),
             { ink:"#444444" });
  }

  // ── The forecast, on the page that has one ──
  // Not drawn at all on the standalone page: the band is where the readings
  // above went, and drawing it here would be a preview of a page the reader
  // will never see. Its row in the list stays, marked — see kdRenderZones.
  // The wall page's band holds the clock as well, ruled off either way, with
  // a hairline between the two.
  if (L.wall && L.rule3Y < L.footY) h += kdRl(18, L.rule3Y, RW, 1);
  if (L.sep2H > 0) h += kdRl(L.sep2X, L.sep2Y, 1, L.sep2H);
  if (L.forecast) {
    var fy = L.rule3Y;
    var olT = ["21:00","00:00","03:00","06:00","09:00"], olV = ["6°","4°","3°","5°","9°"];
    if (!L.wall) h += kdRl(18, fy + 0, RW, 1);
    // The wall page has no heading: the condition word stands in its place.
    if (!L.wall) h += kdT(L.labFcX, L.labFcY, 14, kdPvW("FORECAST", "ПРОГНОЗА"), { ink:capInk, bold:capB });
    var sky = kdPvW("Showers", "Превалявания"), kmh = kdPvW("km/h", "км/ч");
    var isz = L.wall ? KDF.WALL_FC_ICON : 52;
    h += kdBox(L.fcIconX, L.fcIconY, isz, isz, "kd-pl");
    var fsz = L.fcTextW ? Math.min(L.fcTextSz, kdQ(L.fcTextW * 1000, kdAdvanceMille(sky)))
                        : L.fcTextSz;
    // Centred over the forecast's column on the wall page.
    h += kdT(L.wall ? L.fcTextX + Math.max(0, kdQ(L.fcTextW - kdTw(sky, fsz), 2)) : L.fcTextX,
             L.fcTextY + kdQ(L.fcTextSz - fsz, 2), fsz, sky,
             { bold:L.wall || !!(bold & 0x0040) });
    // The wall page sets the high and low by what they print: kdWallFcFit().
    var tsz = L.fcTempSz;
    if (L.wall) {
      tsz = Math.max(tsz, Math.min(kdWallFcTempMax(L),
                                   kdQ((KDF.WALL_X1 - L.fcTempX) * 1000, kdPvFigAdvance("14°/3°"))));
    }
    h += kdT(L.fcTempX, L.fcTempY, tsz, "14°/3°", { bold:true });
    if (L.wall) {
      [kdPvW("wind", "вятър"), "23 " + kmh, kdPvW("8 min", "8 мин")].forEach(function (t, k) {
        h += kdT(L.fcWindX, L.fcWindY + k * kdQ(L.fcWindSz * 4, 3), L.fcWindSz, t, { ink:"#444444" });
      });
    } else {
      h += kdT(L.fcWindX, L.fcWindY, L.fcWindSz,
               kdPvW("wind", "вятър") + " 23 " + kmh + " · " + kdPvW("8 min", "8 мин"), { ink:"#444444" });
    }
    for (i = 0; i < L.olN; i++) {
      var ox = L.olX[i];
      h += kdBox(ox, fy + 8, 88, 92, "kd-pl");
      h += kdT(ox + 6, fy + 12, 14, olT[i], { ink:"#777777", bold:capB });
      h += kdBox(ox + 20, fy + 32, 34, 34, "kd-wk we");
      h += kdT(ox + 20, fy + 70, 22, olV[i], { bold:true });
    }
  }

  // ── The week strip: above the footer upright, beside the clock on its side ──
  // Its cells in the style chosen (kd-wkst), holding the calendar or the
  // forecast (kd-wkfc) — draw_week() and draw_week_fc() in update_dash.sh.
  if (L.week) {
    var wc = L.wkCellW, wx = L.wkX, wst = kdVal("kd-wkst", "0") | 0;
    var wfc = kdVal("kd-wkfc", "0") === "1";
    var wink = ["#000000","#444444","#777777","#aaaaaa"][3 - Math.min(3, kdVal("kd-rulei", "0") | 0)];
    var ruled = function (cx, cy, cw, ch) {
      return "<u style='left:" + cx + "px;top:" + cy + "px;width:" + cw + "px;height:" + ch +
             "px;box-sizing:border-box;border:1px solid " + wink + "'></u>";
    };
    if (L.wkRule) h += kdRl(18, L.wkHdgY - 5, RW, 1);
    if (wfc) {
      var ft = L.wkHdgY, fh = L.wkY + 58 - L.wkHdgY;
      // Tomorrow onwards, so no day is marked as today; the weekend darker,
      // as in the calendar (WF<i>_WE).
      var fn = kdPvW("FR|SA|SU|MO|TU|WE|TH", "ПТ|СБ|НД|ПН|ВТ|СР|ЧТ").split("|"), fv = ["14°","12°","9°","11°","15°","17°","16°"];
      for (i = 0; i < 7; i++) {
        var fx = wx + i * wc, fwe = i === 1 || i === 2;
        if (wst === 0) h += kdBox(fx, ft, wc, fh, fwe ? "kd-wk we" : "kd-wk");
        if (wst === 1) h += ruled(fx, ft, wc, fh);
        h += kdT(fx + kdQ(wc - kdTw(fn[i], 14), 2), ft + 4, 14, fn[i],
                 { ink:fwe && wst ? "#444444" : "#777777" });
        h += kdBox(fx + kdQ(wc - 34, 2), ft + 22, 34, 34,
                   wst === 0 ? (fwe ? "kd-wk we" : "kd-pl") : "kd-wk we");
        h += kdT(fx + kdQ(wc - kdTw(fv[i] + "/4°", 16), 2), ft + 58, 16, fv[i] + "/4°",
                 { bold:!!(bold & 0x0080) });
      }
    } else {
      h += kdT(wx, L.wkHdgY, 15, kdPvW("AUGUST", "АВГУСТ"), { ink:"#777777", bold:capB });
      var nm = kdPvW("MO|TU|WE|TH|FR|SA|SU", "ПН|ВТ|СР|ЧТ|ПТ|СБ|НД").split("|"), dy = [24,25,26,27,28,29,30];
      for (i = 0; i < 7; i++) {
        var today = i === 3, we = i >= 5;
        var inv = today && wst !== 3;
        if (wst === 0) h += kdBox(wx + i * wc, L.wkY, wc, 58, today ? "kd-wk today" : (we ? "kd-wk we" : "kd-wk"));
        else {
          if (wst === 1) h += ruled(wx + i * wc, L.wkY, wc, 58);
          if (inv) h += kdBox(wx + i * wc, L.wkY, wc, 58, "kd-wk today");
          if (today && wst === 3) h += kdBox(wx + i * wc, L.wkY + 55, wc, 3, "kd-pl dk");
        }
        h += kdT(wx + i * wc + kdQ(wc * 22, 81), L.wkY + 6, 14, nm[i],
                 { ink:inv ? "#ffffff" : (today ? "#111111" : (we && wst ? "#444444" : "#777777")) });
        h += kdT(wx + i * wc + kdQ(wc * 26, 81), L.wkY + 26, 30, dy[i],
                 { ink:inv ? "#ffffff" : "#111111", bold:!!(bold & 0x0080) || (today && wst === 3) });
      }
    }
  }
  // On its side, the rule under the top row.
  if (L.land && L.topRowY) h += kdRl(18, L.topRowY, RW, 1);

  // ── The footer, and the status line the FBInk panel draws ──
  h += kdRl(18, L.footY, RW, 1);
  h += kdT(18, L.footY + 8, 15, kdPvW("Measured on site", "Измерено на място"), { ink:"#545c68" });
  // The wall page's reader WiFi, left of the status line: draw_wifi().
  if (L.wall) {
    // At the panel's STAT_SZ, 15: bars 3 px wide, 2 apart, on the baseline.
    var wx = L.statX - 150, wb = L.footY + 8 + Math.round(15 * 0.848);
    for (i = 1; i <= 5; i++) {
      h += "<u style='left:" + (wx + (i - 1) * 5) + "px;top:" + (wb - Math.floor(15 * (i + 1) / 6)) +
           "px;width:3px;height:" + Math.floor(15 * (i + 1) / 6) + "px;background:" +
           (i <= 4 ? "#000" : "#ccc") + "'></u>";
    }
    h += kdT(wx + 30, L.footY + 8, 15, "HomeWiFi", { ink:"#777777" });
  }

  // ── The hit targets ──
  // A button per region, over the drawing, so the picture is the index. Each
  // zone's rectangle is where the layout put that region — kdPvBoxes() — and
  // a region the page does not have gets no target at all: the forecast's row
  // stays in the list on a page with no forecast, but there is nothing on the
  // drawing to point at.
  var boxes = kdPvBoxes(L);
  for (i = 0; i < KD_ZONES.length; i++) {
    var d = KD_ZONES[i];
    var bx = boxes[d.id];
    if (!bx) continue;
    var off = d.show > 0 && !(show & d.show);
    h += "<button type='button' class='kd-hit" + (off ? " off" : "") +
         (kdOpen === d.id ? " on" : "") + "' data-click='kindleZoneOpen'" +
         " data-args='[\"" + d.id + "\"]' title='" + kdEsc(kdZoneText(d, "name")) +
         "' aria-label='" + kdEsc(kdZoneText(d, "name")) + "' style='left:" + bx[0] + "px;top:" +
         bx[1] + "px;width:" + bx[2] + "px;height:" + bx[3] + "px'></button>";
  }

  el.innerHTML = h;
  kdPvWd = L.pageW; kdPvH = L.pageH;
  kdFitPreview();
}

// The panel is drawn at its real size and scaled as one block, so every
// coordinate above is the coordinate the layout file carries. 600 x 800
// upright, 800 x 600 on its side; 180° is drawn upright, the same page.
var kdPvWd = 600, kdPvH = 800;
function kdFitPreview() {
  var scaler = document.getElementById("kd-pv-scaler");
  var panel = document.getElementById("kd-panel");
  if (!scaler || !panel || !scaler.parentElement) return;
  // clientWidth includes the stage's padding on both sides.
  var avail = scaler.parentElement.clientWidth - 28;
  if (avail <= 0) return;
  var k = Math.min(1, avail / kdPvWd);
  // One column: the panel stays on screen above the form it is changing, so
  // it may not take more than its share of the height — see style.css.
  if (window.matchMedia && matchMedia("(max-width:1099px) and (min-height:500px)").matches)
    k = Math.min(k, Math.round(window.innerHeight * 0.4) / kdPvH);
  panel.style.width = kdPvWd + "px";
  panel.style.height = kdPvH + "px";
  panel.style.transform = "scale(" + k + ")";
  scaler.style.width = Math.round(kdPvWd * k) + "px";
  scaler.style.height = Math.round(kdPvH * k) + "px";
}

// ============================================================================
// The zone list: one row per region, the open one carrying its editors
// ============================================================================
// The zone table above keeps its English inline, next to each region's bit
// values — that adjacency is what makes the mapping checkable by eye against
// src/core/Config.h, so it is not replaced by keys. Instead the three text
// fields are looked up per region at render time and fall back to the
// table's own wording when a translation is absent.
//   kdZoneText(d, "name") → kindle.z_<id>_name
function kdZoneText(d, field) {
  var fallback = field === "fill" ? (d.fill && (d.fill[0] === "text" ? d.fill[1] : d.fill[2])) : d[field];
  if (!window.I18n) return fallback;
  var key = "kindle.z_" + d.id + "_" + field;
  var s = I18n.t(key);
  return s === key ? fallback : s;   // t() echoes the key when it has none
}

// NOT kdT() — that is the panel's text-drawing helper (x, y, size, …). This
// is the page's translator.
function kdI18n(key, vars) {
  return window.I18n ? I18n.t("kindle." + key, vars) : key;
}

function kdSwitch(bit, prefix, mask, label, none) {
  if (bit > 0) {
    return "<label class='kd-sw'><input type='checkbox' id='" + prefix + bit + "'" +
           ((mask & bit) ? " checked" : "") + " data-change='kindleTouched'>" +
           kdEsc(label) + "</label>";
  }
  return "<span class='kd-sw dim'>" + kdEsc(none) + "</span>";
}

function kdFillNote(fill, d) {
  if (!fill) return "";
  var label = d ? kdZoneText(d, "fill") : (fill[0] === "text" ? fill[1] : fill[2]);
  if (fill[0] === "jump") {
    return "<button class='btn sm' data-click='kindleJump' data-args='[\"" +
           fill[1] + "\"]'>" + kdEsc(label) + " <span data-icon='arrow-down'></span></button>";
  }
  if (fill[0] === "link") {
    return "<a class='btn sm' href='" + kdEsc(fill[1]) + "'>" + kdEsc(label) +
           " <span data-icon='arrow-right'></span></a>";
  }
  return "<p class='hint' style='margin:0'>" + kdEsc(label) + "</p>";
}

// What the collapsed row says about what is in the region: the reading for a
// region that draws one, how many of them for a region that draws several.
function kdZoneSummary(d) {
  if (d.slot) {
    var z = kdSlot(d.slot);
    if (!z.sensor || !z.metric) return "<span class='badge dim'>" + kdEsc(kdI18n("zoneEmpty")) + "</span>";
    return kdEsc(z.sensor + " · " + z.metric);
  }
  if (d.slots) {
    var n = 0;
    for (var i = 0; i < d.slots.length; i++) {
      var s = kdSlot(d.slots[i]);
      if (s.sensor && s.metric) n++;
    }
    return kdEsc(kdI18n("nFilled", { n: n, total: d.slots.length }));
  }
  return "";
}

function kdHeadingField(which) {
  return "<div class='field' style='max-width:280px'>" +
    "<label class='field-label'>" + kdEsc(kdI18n("headingField")) + "</label>" +
    "<input class='input' maxlength='16' placeholder='" + kdEsc(kdGroupPh[which]) +
      "' value='" + kdEsc(kdGroups[which] || "") + "' data-change='kindleGroupEdit'" +
      " data-args='[\"" + which + "\"]'>" +
    "<p class='hint'>" + kdEsc(kdI18n("headingHint")) + "</p></div>";
}

// One place: which sensor, which reading, what to call it, and how it is drawn.
//
// The sensor and metric dropdowns come from GET /api/sensors, which already
// reports the metrics each sensor publishes. That is what makes the editor
// honest about hardware: a BMP280 offers temperature and pressure and no
// humidity, because that is what it measures, and a BME688 offers AQI because
// it has one.
function kdSlotEditor(key) {
  var z = kdSlot(key), text = (KD_SLOT_TEXT[key] || []).map(function (k) { return kdI18n(k); });
  if (!text.length) text = [key];

  // The sensor this place names may not be among the configured ones — a node
  // that has been removed, or a layout restored from another device. Kept as an
  // option rather than silently reassigned: dropping it would rewrite the
  // reader's page on their behalf just because a sensor was offline.
  var sensorOpts = "<option value=''" + (z.sensor ? "" : " selected") +
                   ">&mdash; " + kdEsc(kdI18n("zoneEmpty")) + " &mdash;</option>";
  var known = false;
  for (var j = 0; j < kdSensors.length; j++) {
    var sel = kdSensors[j].id === z.sensor;
    if (sel) known = true;
    sensorOpts += "<option value='" + kdEsc(kdSensors[j].id) + "'" +
                  (sel ? " selected" : "") + ">" + kdEsc(kdSensorLabel(kdSensors[j].id)) +
                  "</option>";
  }
  if (!known && z.sensor) {
    sensorOpts += "<option value='" + kdEsc(z.sensor) + "' selected>" +
                  kdEsc(z.sensor + " " + kdI18n("notConfigured")) + "</option>";
  }

  var metrics = kdMetricsFor(z.sensor), metricOpts = "", mKnown = false;
  for (var m = 0; m < metrics.length; m++) {
    var msel = metrics[m] === z.metric;
    if (msel) mKnown = true;
    metricOpts += "<option value='" + kdEsc(metrics[m]) + "'" +
                  (msel ? " selected" : "") + ">" + kdEsc(metrics[m]) + "</option>";
  }
  if (!mKnown && z.metric) {
    metricOpts = "<option value='" + kdEsc(z.metric) + "' selected>" +
                 kdEsc(z.metric + " " + kdI18n("notReported")) + "</option>" + metricOpts;
  }

  var empty = !z.sensor || !z.metric;
  // The id is what the preview's hit target and the zone rows scroll to.
  return "<div class='kd-slot' id='kd-zone-" + key + "'>" +
    "<div class='kd-slot-head'>" +
      "<strong>" + kdEsc(text[0]) + "</strong>" +
      (empty ? "<span class='badge dim'>" + kdEsc(kdI18n("zoneEmpty")) + "</span>"
             : "<span class='badge acc'>" +
               kdEsc(kdPvValue(z) + kdPvUnit(z)) + "</span>") +
      "<span style='flex:1'></span>" +
      (empty ? "" : "<button class='btn sm' data-click='kindleSlotClear' data-args='[\"" +
                    key + "\"]'><span data-icon='trash'></span> " + kdEsc(kdI18n("emptyIt")) + "</button>") +
    "</div>" +
    (text[1] ? "<p class='hint' style='margin:0 0 8px'>" + kdEsc(text[1]) + "</p>" : "") +
    "<div class='kd-fields'>" +
      "<div class='field'><label class='field-label'>" + kdEsc(kdI18n("fSensor")) + "</label>" +
        "<select class='input' data-change='kindleSlotEdit' data-args='[\"" + key +
        "\",\"sensor\"]'>" + sensorOpts + "</select></div>" +
      "<div class='field'><label class='field-label'>" + kdEsc(kdI18n("fReading")) + "</label>" +
        "<select class='input' data-change='kindleSlotEdit' data-args='[\"" + key +
        "\",\"metric\"]'>" + metricOpts + "</select></div>" +
      "<div class='field'><label class='field-label'>" + kdEsc(kdI18n("fCaption")) + "</label>" +
        "<input class='input' maxlength='16' placeholder='" + kdEsc(z.shown || "") +
        "' value='" + kdEsc(z.label || "") + "' data-change='kindleSlotEdit'" +
        " data-args='[\"" + key + "\",\"label\"]'></div>" +
      "<div class='field'><label class='field-label'>" + kdEsc(kdI18n("fDecimals")) + "</label>" +
        kdDecimalSelect(key, z.decimals) + "</div>" +
      "<div class='field'><label class='field-label'>" + kdEsc(kdI18n("fInk")) + "</label>" +
        kdInkSelect(key, z.ink | 0) + "</div>" +
    "</div>" +
    "<div class='kd-flags'>" +
      kdFlagBox(key, kdFlags.unit,  kdI18n("flagUnit")) +
      kdFlagBox(key, kdFlags.bold,  kdI18n("swBold")) +
      kdFlagBox(key, kdFlags.age,   kdI18n("flagAge")) +
      (z.metric === "pressure"
        ? kdFlagBox(key, kdFlags.trend, kdI18n("flagTrend")) : "") +
      kdFlagBox(key, kdFlags.heavy, kdI18n("flagHeavy")) +
      kdFlagBox(key, kdFlags.inv,   kdI18n("flagInv")) +
      // The wall grid draws it; any place's choice keeps its history.
      (/^g\d$/.test(key) ? kdFlagBox(key, kdFlags.line, kdI18n("flagLine")) : "") +
    "</div></div>";
}

function kdDecimalSelect(key, dec) {
  var html = "<select class='input' data-change='kindleSlotEdit' data-args='[\"" +
             key + "\",\"decimals\"]'><option value='" + kdAutoDec + "'" +
             (dec === kdAutoDec ? " selected" : "") + ">" + kdEsc(kdI18n("decAuto")) + "</option>";
  for (var d = 0; d <= 3; d++) {
    html += "<option value='" + d + "'" + (dec === d ? " selected" : "") + ">" + d + "</option>";
  }
  return html + "</select>";
}

// How dark the value is drawn. Four levels rather than a colour picker: the
// panel has sixteen real grey levels and the ones worth having are the ones far
// enough apart to render solid, which is what the page's palette already is.
function kdInkSelect(key, ink) {
  var html = "<select class='input' data-change='kindleSlotEdit' data-args='[\"" +
             key + "\",\"ink\"]'>";
  var n = kdInks.length ? kdInks.length : KD_INK_NAME.length;
  for (var i = 0; i < n; i++) {
    html += "<option value='" + i + "'" + (ink === i ? " selected" : "") + ">" +
            kdEsc(KD_INK_NAME[i] ? kdI18n(KD_INK_NAME[i]) : String(i)) + "</option>";
  }
  return html + "</select>";
}

function kdFlagBox(key, bit, label) {
  var on = (kdSlot(key).flags & bit) !== 0;
  return "<label class='kd-flag'><input type='checkbox'" + (on ? " checked" : "") +
         " data-change='kindleSlotFlag' data-args='[\"" + key + "\"," + bit + "]'>" +
         kdEsc(label) + "</label>";
}

// The chart's two lines (chart_a/chart_b): the default, each of the eleven
// places — numbered as the collector stores them, KZ_HERO..KZ_IN3 plus one —
// with what is in it now, and for the dashed line none. Built here rather
// than as data-i18n markup because the text follows the places, so it is
// redrawn with them and on a language switch; the selection is kept.
var KD_CHART_PLACES = ["hero","big","g1","g2","g3","g4","g5","g6","in1","in2","in3"];
function kdChartOpts() {
  [["kd-cha", "chartDefA", false], ["kd-chb", "chartDefB", true]].forEach(function (c) {
    var sel = document.getElementById(c[0]);
    if (!sel) return;
    var keep = sel.value || "0";
    var o = [[0, kdI18n(c[1])]];
    KD_CHART_PLACES.forEach(function (k, i) {
      var z = kdZones[k] || {};
      var what = (z.sensor && z.metric) ? (z.label || z.shown || z.metric) : kdI18n("chartEmpty");
      o.push([i + 1, kdI18n("chPlace_" + k) + " — " + what]);
    });
    if (c[2]) o.push([255, kdI18n("chartNone")]);
    sel.innerHTML = "";
    o.forEach(function (x) {
      var el = document.createElement("option");
      el.value = String(x[0]); el.textContent = x[1];
      sel.appendChild(el);
    });
    sel.value = keep;
    if (sel.value !== keep) sel.value = "0";
  });
}

function kdRenderZones() {
  kdChartOpts();
  var box = document.getElementById("kd-zones");
  if (!box) return;
  var show = kdLoaded ? kdMaskOf(KD_SHOW, "kd-s-") : kdShowInit;
  var bold = kdLoaded ? kdMaskOf(KD_BOLD, "kd-b-") : kdBoldInit;

  var html = "", spanOpened = false;
  // The forecast's row on a page with no forecast band. It stays in the list —
  // its weight switch is a bit of the mask, and a bit with no checkbox in the
  // DOM is a bit dropped on the next Save — but it says what it is.
  var noFc = !kdShape().forecast;
  // SAID WHERE THE ROWS ARE. A slots read that failed leaves every place
  // looking empty, and eleven empty rows are exactly what a device with
  // nothing configured looks like — so without this the form quietly
  // misdescribes a reader that may be fully set up. kindleSave() will not
  // send them; this is the half the reader can see.
  if (kdSlotsOk === false) {
    // Carries its own <strong>; it comes from the static dictionary, never
    // from device data, so it is not escaped.
    html += "<p class='hint' id='kd-zones-unread' style='margin:0 0 10px'>" +
            kdI18n("zonesUnread") + "</p>";
  }
  for (var i = 0; i < KD_ZONES.length; i++) {
    var d = KD_ZONES[i], open = kdOpen === d.id;

    // The two page-wide rows are separated by a heading rather than just sat
    // at the bottom: they are not places on the panel, and a list of regions
    // that ends with two non-regions is the confusion this replaced.
    if (d.span && !spanOpened) {
      spanOpened = true;
      html += "<p class='kd-zsplit'>" + kdEsc(kdI18n("zsplit")) + "</p>";
    }

    var body = "";
    if (open) {
      if (d.head) body += kdHeadingField(d.head);
      if (d.slot) body += kdSlotEditor(d.slot);
      if (d.slots) for (var s = 0; s < d.slots.length; s++) body += kdSlotEditor(d.slots[s]);
      if (d.fill) body += "<div class='kd-fillnote'>" + kdFillNote(d.fill, d) + "</div>";
    }

    html +=
      "<div class='kd-zone" + (open ? " open" : "") + "' id='kd-zrow-" + d.id + "'>" +
        "<div class='kd-zbar'>" +
          "<button type='button' class='kd-zhead' data-click='kindleZoneOpen'" +
            " data-args='[\"" + d.id + "\"]' aria-expanded='" + (open ? "true" : "false") +
            "' aria-controls='kd-zbody-" + d.id + "'>" +
            "<span class='kd-zchev' data-icon='chevron-right'></span>" +
            "<span class='kd-ztext'><strong>" + kdEsc(kdZoneText(d, "name")) + "</strong>" +
              "<span class='kd-zwhere'>" + kdEsc(kdZoneText(d, "where")) + "</span></span>" +
            "<span class='kd-zsum'>" +
              ((noFc && d.id === "fc")
                ? "<span class='badge dim'>" + kdEsc(kdI18n("notOnThisPage")) + "</span>"
                : kdZoneSummary(d)) + "</span>" +
          "</button>" +
          "<div class='kd-zsw'>" +
            kdSwitch(d.show, "kd-s-", show, kdI18n("swShown"), d.show === -1 ? kdI18n("swModule") : kdI18n("swAlways")) +
            kdSwitch(d.bold, "kd-b-", bold, kdI18n("swBold"), "—") +
          "</div>" +
        "</div>" +
        "<div class='kd-zbody' id='kd-zbody-" + d.id + "'" + (open ? "" : " hidden") + ">" +
          body +
        "</div>" +
      "</div>";
  }
  box.innerHTML = html;

  var filled = 0, keys = Object.keys(kdZones);
  for (var k = 0; k < keys.length; k++) {
    if (kdZones[keys[k]].sensor && kdZones[keys[k]].metric) filled++;
  }
  var count = document.getElementById("kd-slot-count");
  if (count) count.textContent = kdI18n("placesFilled", { filled: filled, total: kdOrder.length || 11 });

  if (window.Icons && Icons.swap) Icons.swap(box);
}

// The masks before the first render, when there are no checkboxes to read yet.
var kdShowInit = 0x1FF, kdBoldInit = 0;

// ── Opening a region ────────────────────────────────────────────────────────
// From the list or from the panel; either way the row expands and the panel
// marks it. An index whose entries are not links is just a list.
function kindleZoneOpen(id) {
  kdOpen = (kdOpen === id) ? "" : id;
  kdRenderZones();
  kdRenderPreview();
  if (!kdOpen) return;
  var row = document.getElementById("kd-zrow-" + id);
  if (!row) return;
  try { row.scrollIntoView({ block:"nearest", behavior:"smooth" }); }
  catch (e) { /* older engines: the expansion is enough */ }
}

// Take the reader to the control that fills a region, and flash it, rather
// than naming it and leaving them to find it four cards down.
function kindleJump(id) {
  var el = document.getElementById(id);
  if (!el) return;
  // Redesign 3a split the page into Zones / Whole page / Reader tabs, so a
  // target this jumps to (e.g. Clock, from the "hero" zone's fill note) can
  // now be sitting in a tab that isn't the active one — switch first, or the
  // scroll lands on a hidden element and does nothing.
  var panel = el.closest("[data-panel]");
  if (panel && panel.hidden) kdActivateTab(panel.getAttribute("data-panel"));
  try { el.scrollIntoView({ block:"center", behavior:"smooth" }); }
  catch (e) { el.scrollIntoView(); }
  el.classList.add("kd-flash");
  setTimeout(function () { el.classList.remove("kd-flash"); }, 1400);
}

// ── Inspector tabs (redesign 3a) ────────────────────────────────────────────
// Purely a visibility switch over the three [data-panel] groups; nothing
// about the form/save/preview logic changes with the active tab.
function kdActivateTab(name) {
  var tabs = document.getElementById("kd-tabs");
  if (tabs) {
    Array.prototype.forEach.call(tabs.querySelectorAll("button[data-tab]"), function (b) {
      b.classList.toggle("active", b.getAttribute("data-tab") === name);
    });
  }
  Array.prototype.forEach.call(document.querySelectorAll("[data-panel]"), function (p) {
    p.hidden = p.getAttribute("data-panel") !== name;
  });
}

function kdTabInit() {
  var tabs = document.getElementById("kd-tabs");
  if (!tabs || tabs._kdWired) return;
  tabs._kdWired = true;
  tabs.addEventListener("click", function (ev) {
    var b = ev.target.closest("button[data-tab]");
    if (!b) return;
    kdActivateTab(b.getAttribute("data-tab"));
  });
}

// ============================================================================
// One save, and a bar that says what is in it
// ============================================================================
// EVERY EDIT LANDS HERE. The two endpoints are written together by one button,
// so there is no longer a working copy that a Save somewhere else does not
// cover — which is what made editing a place and pressing Save store nothing
// and report success.
function kdSnapshot() {
  return JSON.stringify({
    face:kdVal("kd-face","0"),
    face_custom:(document.getElementById("kd-face-custom") || {}).value || "",
    lang:kdVal("kd-lang","0"),
    clock:kdVal("kd-clock","0"), time:kdVal("kd-time","0"), date:kdVal("kd-date","0"),
    press:kdVal("kd-press","0"), dec:kdVal("kd-dec","1"),
    refresh:kdVal("kd-refresh",""), follow:kdVal("kd-follow","1"),
    pin:kdVal("kd-clockpin","1"), res:kdVal("kd-fbink-res","0"),
    layout:kdVal("kd-layout","0"), page:kdVal("kd-page","0"), wpage:kdVal("kd-wpage","0"), cha:kdVal("kd-cha","0"), chb:kdVal("kd-chb","0"), rot:kdVal("kd-rot","0"), prot:kdVal("kd-prot","-1"), csync:kdCsyncDays(),
    bdev:kdVal("kd-bdev","0"), bbar:kdVal("kd-bbar","0"),
    wkfc:kdVal("kd-wkfc","0"), wkst:kdVal("kd-wkst","0"),
    rulew:kdVal("kd-rulew","0"), rulei:kdVal("kd-rulei","0"), rules:kdVal("kd-rules","0"),
    outsz:kdVal("kd-outsz","100"), insz:kdVal("kd-insz","100"),
    out:kdVal("kd-outdoor-sensor",""), inn:kdVal("kd-indoor-sensor",""),
    show:kdMaskOf(KD_SHOW,"kd-s-"), bold:kdMaskOf(KD_BOLD,"kd-b-"),
    zones:kdZones, groups:kdGroups
  });
}

function kdDirtyRefresh() {
  var bar = document.getElementById("kd-savebar");
  var out = document.getElementById("kd-dirty");
  if (!bar || !out) return;
  if (!kdLoaded) { bar.hidden = true; return; }
  var now = kdSnapshot();
  if (now === kdBase) { bar.hidden = true; return; }

  // WHAT is unsaved, not just that something is — a count against a page this
  // long is the difference between "I can press Save" and "what did I touch".
  var a = JSON.parse(kdBase), b = JSON.parse(now), parts = [], n = 0, k;
  for (k in b) {
    if (k === "zones" || k === "groups") continue;
    if (String(a[k]) !== String(b[k])) n++;
  }
  if (n) parts.push(kdI18n(n === 1 ? "dirtySetting" : "dirtySettings", { n: n }));
  var z = 0;
  for (k in b.zones) {
    if (JSON.stringify(a.zones[k]) !== JSON.stringify(b.zones[k])) z++;
  }
  if (z) parts.push(kdI18n(z === 1 ? "dirtyPlace" : "dirtyPlaces", { n: z }));
  if (JSON.stringify(a.groups) !== JSON.stringify(b.groups)) parts.push(kdI18n("dirtyHeading"));

  out.innerHTML = "<strong>" + kdEsc(kdI18n("dirty")) + "</strong> " +
                  kdEsc(parts.length ? parts.join(", ") : kdI18n("dirtyChanges"));
  bar.hidden = false;
}

// Every control on the page routes here through data-change, so nothing can be
// edited without the bar noticing. The ones that also change what the panel
// looks like redraw it; they all do, in practice, which is the point.
//
// IT DOES NOT REBUILD THE REGION ROWS. They are innerHTML, so rebuilding them
// destroys the control the reader has just used and takes the focus out of it
// — a switch that cannot be toggled twice without reaching for it again. The
// rows are rebuilt where their CONTENT changes: a place's sensor (the summary
// says which), a row opening, and the two unit controls, which decide what the
// open row's value badges read.
function kindleTouched(ev) {
  var el = (this && this.nodeType === 1) ? this : (ev && ev.target);
  var id = el ? el.id : "";
  kindleClockChanged();
  // kd-layout is in the list because the region rows say which page they are
  // describing: the forecast's row is marked when the page has no band for it.
  if (id === "kd-press" || id === "kd-dec" || id === "kd-layout" || id === "kd-rot" ||
      id === "kd-page" || id === "kd-wpage") kdRenderZones();
  kdRenderPreview();
  kdCadenceRender();
  kdLayoutRender();
  kdCsyncRender();
  kdDirtyRefresh();
}

function kindleSlotEdit(key, field, ev) {
  var z = kdSlot(key);
  var v = kdEventValue(this, ev, "value");
  if (v === undefined) return;
  if (field === "decimals" || field === "ink") z[field] = parseInt(v, 10);
  else                                         z[field] = v;

  // Changing the sensor can invalidate the metric — a BME688's "aqi" means
  // nothing on a BMP280. Reset to the new sensor's first reading rather than
  // leaving a pairing that will never resolve.
  if (field === "sensor") {
    if (!v) { z.metric = ""; }
    else {
      var ms = kdMetricsFor(v);
      if (ms.indexOf(z.metric) < 0) z.metric = ms.length ? ms[0] : "";
    }
  }
  // THE ROW SAYS WHAT IS IN IT, so the three fields that change what it says
  // redraw it. The metric is most of the row: the summary under the name, the
  // value badge beside it, and the Tendency arrow — which exists only for
  // pressure, and stayed on screen with its flag still set after the place was
  // moved to a metric the device ignores it for.
  //
  // Not the caption: it is typed, the dispatcher fires on "input" as well as
  // "change", and rebuilding on a keystroke takes the cursor with it. These
  // three are dropdowns, which commit once.
  if (field === "sensor" || field === "metric" || field === "decimals") {
    kdRenderZones();
  }
  // The panel always, because every one of these fields appears on it — the
  // caption included, which is why a caption being typed still redraws this
  // much and no more.
  kdRenderPreview();
  kdDirtyRefresh();
}

function kindleSlotFlag(key, bit, ev) {
  var on = kdEventValue(this, ev, "checked");
  if (on === undefined) return;
  var z = kdSlot(key);
  z.flags = on ? (z.flags | bit) : (z.flags & ~bit);
  kdRenderPreview();
  kdDirtyRefresh();
}

function kindleSlotClear(key) {
  kdZones[key] = { sensor:"", metric:"", label:"", shown:"",
                   flags:kdFlags.unit, decimals:kdAutoDec, ink:0 };
  kdRenderZones();
  kdRenderPreview();
  kdDirtyRefresh();
}

function kindleGroupEdit(which, ev) {
  var v = kdEventValue(this, ev, "value");
  if (v === undefined) return;
  kdGroups[which] = v;
  kdRenderPreview();
  kdDirtyRefresh();
}

// THE ELEMENT, NOT THE EVENT.
//
// core.js's dispatcher calls a handler as `fn.apply(el, args)` when the tag
// carries data-args, and as `fn.call(el, ev)` when it does not — so a handler
// that takes arguments never receives the event at all. The version of this
// editor that read `ev.target.value` was therefore reading undefined and
// storing "" every time somebody chose a sensor from the dropdown: the control
// looked like it worked and the value it set was empty.
//
// `this` is the element in both cases, which is what makes it the reliable one
// to read. The event is kept as a fallback for a caller that passes one.
function kdEventValue(self, ev, prop) {
  var el = (self && self.nodeType === 1) ? self : (ev && ev.target);
  return el ? el[prop] : undefined;
}

// ── The cadence, as three named choices ─────────────────────────────────────
// "How often should the page reload" is not a question anybody wants to answer
// in seconds against an interval whose cost is not written down.
var KD_CAD = {
  fast:     { sec:60,  follow:1, pin:1, says:"cadFastSays" },
  balanced: { sec:300, follow:1, pin:1, says:"cadBalancedSays" },
  saver:    { sec:600, follow:0, pin:0, says:"cadSaverSays" }
};

// "By hand…" once chosen stays chosen. kdCadenceName() reads the VALUES, and
// the values in the custom fields routinely match a preset — they start at
// whatever the last named choice left in them. So every edit anywhere on the
// page hid the fields the reader had just opened, and typing 600 into the
// interval passed through 60 on the way, which IS a preset: the field being
// typed into vanished after the second keystroke and took the focus with it.
var kdCadOpen = false;

function kdCadenceName() {
  var sec = kdVal("kd-refresh", "") | 0;
  var follow = kdVal("kd-follow", "1"), pin = kdVal("kd-clockpin", "1");
  for (var k in KD_CAD) {
    if (KD_CAD[k].sec === sec && String(KD_CAD[k].follow) === follow &&
        String(KD_CAD[k].pin) === pin) return k;
  }
  return "custom";
}

function kdCadenceRender() {
  var seg = document.getElementById("kd-cad");
  if (!seg) return;
  var name = kdCadenceName();
  var b = seg.querySelectorAll("button");
  var marked = kdCadOpen ? "custom" : name;
  for (var i = 0; i < b.length; i++) {
    var raw = b[i].getAttribute("data-args") || "[]";
    var mine = raw.indexOf('"' + marked + '"') >= 0;
    b[i].classList.toggle("active", mine);
    b[i].setAttribute("aria-pressed", mine ? "true" : "false");
  }
  var custom = document.getElementById("kd-cad-custom");
  if (custom) custom.style.display = (name === "custom" || kdCadOpen) ? "" : "none";
  var says = document.getElementById("kd-cad-says");
  if (says) says.textContent = KD_CAD[name] ? kdI18n(KD_CAD[name].says) : "";
  var badge = document.getElementById("kd-cad-badge");
  if (badge) {
    var sec = kdVal("kd-refresh", "") | 0;
    badge.textContent = sec ? ("≤ " + sec + " s") : kdI18n("asBuiltShort");
  }
}

function kindleCadence(name) {
  if (name === "custom") {
    // Nothing to set: the fields are simply revealed, holding whatever the
    // named choice last left in them. The latch is what keeps them revealed.
    kdCadOpen = true;
    kdCadenceRender();
    var f = document.getElementById("kd-refresh");
    if (f) f.focus();
    return;
  }
  var c = KD_CAD[name];
  if (!c) return;
  kdCadOpen = false;
  kdSet("kd-refresh", c.sec);
  kdSet("kd-follow", c.follow);
  kdSet("kd-clockpin", c.pin);
  kindleTouched();
}

// What the chosen shape means, said under the control. `auto` is the one that
// needs saying: it is not a shape, it is the collector deciding minute by
// minute, so the preview beside it is the ordinary page and the reader has to
// know that is a default rather than a promise.
var KD_LAYOUT_SAYS = { "0": "shapeSays0", "1": "shapeSays1", "2": "shapeSays2" };

function kdLayoutRender() {
  var el = document.getElementById("kd-layout-says");
  if (el) el.textContent = kdI18n(KD_LAYOUT_SAYS[kdVal("kd-layout", "0")] || "shapeSays0");
}

// ── The custom face field, and the date format ──────────────────────────────
// Both are hidden rather than disabled when they do not apply: a control that
// is visible but does nothing is a question the page is asking and then
// ignoring the answer to.
function kindleFaceChanged() {
  var row = document.getElementById("kd-face-custom-row");
  if (row) row.style.display = (kdVal("kd-face", "0") === "6") ? "" : "none";
  kindleTouched();
}

function kindleClockChanged() {
  var hint = document.getElementById("kd-date-hint");
  var dated = kdVal("kd-clock", "0") === "3";
  if (hint) hint.style.display = dated ? "none" : "";
  var field = document.getElementById("kd-date-field");
  if (field) field.classList.toggle("kd-dim", !dated);
}

// ── Asking the reader what it is ────────────────────────────────────────────
// /kindle/probe is served BY THE COLLECTOR and reports what the requesting
// browser is, so it has to be opened on the reader itself. The page cannot
// answer the question from here — it can say precisely where the answer is.
function kindleProbe() {
  var out = document.getElementById("kd-probe-out");
  if (out) {
    // Its own markup, from the static dictionary.
    out.innerHTML = kdI18n("probeSays");
  }
  window.open("/kindle/probe", "_blank", "noopener");
}

// ============================================================================
// Load and save
// ============================================================================
// The two labels that carry what this build is, and so are not data-i18n
// markup: redrawn on a language switch too.
var kdPageW = 600;
function kdBuiltLabels() {
  var asBuilt = document.querySelector("#kd-lang option[value='0']");
  if (asBuilt) {
    asBuilt.textContent = kdI18n("wordingAsBuilt") +
      (kdLangBuilt === 2 ? " (Български)" : kdLangBuilt === 1 ? " (English)" : "");
  }
  // THE BADGE IS ABOUT THE DRAWING UNDER IT, which is the 600 px layout these
  // coordinates come from — KINDLE_PAGE_W scales every size in the firmware's
  // stylesheet from that same 600, so the proportions hold at any width. Both
  // the FBInk resolution and a build-time page width are numbers for something
  // else, and either one printed here alone says the preview is a width it is
  // not.
  var size = document.getElementById("kd-pv-size");
  if (size) size.textContent = kdPageW === 600 ? kdI18n("pvSize")
                                               : kdI18n("pvSizeOther", { w: kdPageW });
}

function kindleRender(d) {
  // "As built" names the language it actually resolves to. Without this the
  // option is a promise the page cannot keep: a reader looking at it has no
  // way to know whether leaving it there means English or Bulgarian, and the
  // collector already sends the answer.
  kdLangBuilt = d.lang_built | 0;
  kdPageW = (d.page_w | 0) || 600;
  kdBuiltLabels();
  kdSet("kd-lang",  d.lang);
  kdSet("kd-face",  d.face);
  kdSet("kd-clock", d.clock_style);
  kdSet("kd-time",  d.time_format);
  kdSet("kd-date",  d.date_format);
  kdSet("kd-press", d.pressure_unit);
  kdSet("kd-dec",   d.decimals);

  var fc = document.getElementById("kd-face-custom");
  if (fc) fc.value = d.face_custom || "";

  kdSet("kd-refresh",   d.refresh_sec || "");
  kdSet("kd-follow",    (d.follow_data === 0) ? 0 : 1);
  kdSet("kd-clockpin",  (d.clock_pin_refresh === 0) ? 0 : 1);
  kdSet("kd-fbink-res", d.fbink_res_w || 0);
  kdSet("kd-layout",    d.layout_mode || 0);
  kdSet("kd-page",      d.page_style || 0);
  kdChartOpts();
  kdSet("kd-cha",       d.chart_a || 0);
  kdSet("kd-chb",       d.chart_b == null ? 0 : d.chart_b);
  kdSet("kd-wpage",     d.web_style || 0);
  kdSet("kd-rot",       d.rotation || 0);
  // -1 is "the same as the panel", and what a collector too old to send the
  // key means too.
  kdSet("kd-prot",      d.page_rotation == null ? -1 : d.page_rotation);
  kdSet("kd-bdev",      d.browser_dev || 0);
  kdSet("kd-bbar",      d.browser_bar || 0);
  kdCsyncSet(d.clock_sync);
  // The week strip and the rules; 0 in each is the page as it always was,
  // and what a collector too old to send them means.
  kdSet("kd-wkfc",  d.week_forecast || 0);
  kdSet("kd-wkst",  d.week_style || 0);
  kdSet("kd-rulew", d.rule_weight || 0);
  kdSet("kd-outsz", d.out_size || 100);
  kdSet("kd-insz",  d.in_size || 100);
  kdSet("kd-rulei", d.rule_ink || 0);
  kdSet("kd-rules", d.rule_style || 0);
  kdSetSensor("kd-outdoor-sensor", d.outdoor_sensor, "outdoor");
  kdSetSensor("kd-indoor-sensor",  d.indoor_sensor,  "indoor");

  // The clock is not one of the stored bits (see KSHOW_CLOCK): it comes back
  // on its own, and a collector too old to send it has the clock on.
  kdShowInit = (d.show | 0) | (d.clock === 0 ? 0 : 0x0100);
  kdBoldInit = d.bold | 0;
  kdRenderZones();
  kindleFaceChangedQuiet();
  kindleClockChanged();
  kdLayoutRender();
  // What the DEVICE holds decides whether the fields start open; the latch is
  // the reader's choice within this page load, and a reload is not one.
  kdCadOpen = false;
  kdCadenceRender();
  kdRenderPreview();
}

// The same as kindleFaceChanged without the touch: used while loading, where
// every control is being set to what the device already holds.
function kindleFaceChangedQuiet() {
  var row = document.getElementById("kd-face-custom-row");
  if (row) row.style.display = (kdVal("kd-face", "0") === "6") ? "" : "none";
}

// The places, asked for again while the collector says it has not read them off
// its flash yet (503, the first seconds after a start) — or null.
function kdSlotsRead(more) {
  return fetchWithTimeout("/api/kindle/slots", {}, 15000)
    .then(function (r) {
      if (r.ok) return r.json();
      if (r.status !== 503 || !more) return null;
      return new Promise(function (res) { setTimeout(res, 2500); })
        .then(function () { return kdSlotsRead(more - 1); });
    })
    .catch(function () { return null; });
}

function kindleRefresh() {
  kdLoaded = false;
  return Promise.all([
    fetchWithTimeout("/api/kindle/config", {}, 15000).then(function (r) {
      if (r.status === 404) throw new Error("not-in-build");
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }),
    kdSlotsRead(2)
  ])
    .then(function (both) {
      var s = both[1];
      kdSlotsOk = !!s;
      if (s) {
        kdZones = s.zones || {};
        kdOrder = s.order || [];
        kdInks  = s.inks || [];
        kdAutoDec = s.auto_decimals;
        kdGroups  = { out:s.group_out_set || "", in:s.group_in_set || "" };
        kdGroupPh = { out:s.group_out || "OUTSIDE", in:s.group_in || "INSIDE" };
      }
      kindleRender(both[0]);
      kdLoaded = true;
      kdBase = kdSnapshot();
      kdDirtyRefresh();
    })
    .catch(function (e) {
      var form = document.getElementById("kd-form");
      var bar = document.getElementById("kd-savebar");
      if (bar) bar.hidden = true;
      if (!form) return;
      var t = window.I18n ? I18n.t : function (k) { return k; };
      if (e && e.message === "not-in-build") {
        // Named rather than shown as an empty form, for the same reason the
        // battery-nodes page does it: a page that looks merely blank sends
        // people looking for a fault that is not there.
        // Strings carry their own <code> markup (trusted, from the static
        // i18n dictionary — not escaped, same as the rest of this page's
        // hand-built HTML strings).
        form.innerHTML =
          '<div class="card"><div class="card-body"><p class="hint">' +
          t("kindle.notInBuild") + "</p></div></div>";
      } else {
        form.innerHTML =
          '<div class="card"><div class="card-body"><p class="hint">' +
          esc(t("kindle.couldNotRead")) + "</p></div></div>";
      }
    });
}

function kdConfigBody() {
  var body = new URLSearchParams();
  body.set("face",          kdVal("kd-face", "0"));
  body.set("face_custom",   (document.getElementById("kd-face-custom") || {}).value || "");
  body.set("lang",          kdVal("kd-lang", "0"));
  body.set("clock_style",   kdVal("kd-clock", "0"));
  body.set("time_format",   kdVal("kd-time", "0"));
  body.set("date_format",   kdVal("kd-date", "0"));
  body.set("pressure_unit", kdVal("kd-press", "0"));
  body.set("decimals",      kdVal("kd-dec", "1"));
  body.set("bold",          kdMaskOf(KD_BOLD, "kd-b-"));
  var show = kdMaskOf(KD_SHOW, "kd-s-");
  body.set("show",          show & 0xFF);
  body.set("clock",         (show & 0x0100) ? 1 : 0);
  body.set("rotation",      kdVal("kd-rot", "0"));
  body.set("page_rotation", kdVal("kd-prot", "-1"));
  body.set("browser_dev",   kdVal("kd-bdev", "0"));
  body.set("browser_bar",   kdVal("kd-bbar", "0"));
  body.set("clock_sync",    kdCsyncDays());
  body.set("week_forecast", kdVal("kd-wkfc", "0"));
  body.set("week_style",    kdVal("kd-wkst", "0"));
  body.set("rule_weight",   kdVal("kd-rulew", "0"));
  body.set("out_size",      kdVal("kd-outsz", "100"));
  body.set("in_size",       kdVal("kd-insz", "100"));
  body.set("rule_ink",      kdVal("kd-rulei", "0"));
  body.set("rule_style",    kdVal("kd-rules", "0"));
  body.set("refresh_sec",   kdVal("kd-refresh", "") || "0");
  body.set("follow_data",   kdVal("kd-follow", "1"));
  body.set("clock_pin_refresh", kdVal("kd-clockpin", "1"));
  body.set("fbink_res_w",   kdVal("kd-fbink-res", "0"));
  body.set("layout_mode",   kdVal("kd-layout", "0"));
  body.set("page_style",    kdVal("kd-page", "0"));
  body.set("web_style",     kdVal("kd-wpage", "0"));
  body.set("chart_a",       kdVal("kd-cha", "0"));
  body.set("chart_b",       kdVal("kd-chb", "0"));
  body.set("outdoor_sensor", (document.getElementById("kd-outdoor-sensor") || {}).value || "");
  body.set("indoor_sensor",  (document.getElementById("kd-indoor-sensor") || {}).value || "");
  return body;
}

function kdSlotsBody() {
  // ONLY THE FIELDS THE DEVICE READS. `shown` is what the caption WILL render
  // as, derived on the collector from the metric table — it comes down with the
  // layout so the form can offer it as a placeholder, and sending it back is a
  // quarter of the payload spent on a value the firmware ignores. On a body
  // that reaches two kilobytes fully filled in, and travels to a device whose
  // segments are about 1.4 KB, a quarter matters.
  var out = {};
  Object.keys(kdZones).forEach(function (k) {
    var z = kdZones[k];
    out[k] = { sensor:z.sensor || "", metric:z.metric || "", label:z.label || "",
               flags:z.flags | 0, decimals:z.decimals | 0, ink:z.ink | 0 };
  });
  return JSON.stringify({ zones:out, group_out:kdGroups.out, group_in:kdGroups["in"] });
}

// BOTH ENDPOINTS, ONE BUTTON, ONE MESSAGE — and the appearance first, because
// it is the one whose failure the reader can see without opening this page
// again.
//
// Said in terms of the PANEL, not of the server: "Saved" alone would leave
// somebody standing in front of a reader that has not repainted yet wondering
// whether it worked.
function kindleSave() {
  var slots = 0, wrote = "";
  // THE PLACES ARE NOT SENT IF THEY WERE NEVER READ. A slots GET that 404s
  // (older firmware), times out, or comes back refused leaves every place
  // looking empty in a form that cannot tell that from a device with nothing
  // configured — and posting it back erases the reader's whole layout while
  // reporting success. The appearance is still saved: it is on screen, it was
  // read, and it is what the reader came to change.
  if (!kdSlotsOk) {
    return postWithCsrf("/api/kindle/config", {
      body: kdConfigBody(),
      headers: { "Content-Type": "application/x-www-form-urlencoded" }
    })
      .then(function (r) { return r.json(); })
      .then(function (d) {
        if (!d || !d.ok) throw new Error((d && d.error) || kdI18n("saveAppearRefused"));
        return kindleRefresh();
      })
      .then(function () {
        kdMsg(kdI18n("savedAppearanceOnly"), "ok");
      })
      .catch(function (e) {
        kdMsg(kdI18n("saveFailed", { why: (e && e.message) || "?" }) + " " +
              kdI18n("saveNothing"), "err");
      });
  }
  return postWithCsrf("/api/kindle/config", {
    body: kdConfigBody(),
    headers: { "Content-Type": "application/x-www-form-urlencoded" }
  })
    .then(function (r) { return r.json(); })
    .then(function (d) {
      if (!d || !d.ok) throw new Error((d && d.error) || kdI18n("saveAppearRefused"));
      // Written, and the reader will see it on the next repaint whatever
      // happens to the second half — so a failure below cannot claim nothing
      // changed.
      wrote = kdI18n("saveHalf");
      return postWithCsrf("/api/kindle/slots", {
        body: kdSlotsBody(),
        headers: { "Content-Type": "application/json" }
      });
    })
    .then(function (r) { return r.json(); })
    .then(function (d) {
      if (!d || !d.ok) throw new Error((d && d.error) || kdI18n("savePlacesRefused"));
      slots = d.count | 0;
      return kindleRefresh();
    })
    .then(function () {
      kdMsg(kdI18n(slots === 1 ? "savedOne" : "savedMany", { n: slots }), "ok");
    })
    .catch(function (e) {
      kdMsg(kdI18n("saveFailed", { why: (e && e.message) || "?" }) + " " +
            (wrote || kdI18n("saveNothing")), "err");
    });
}

function kindleDiscard() {
  return kindleRefresh().then(function () {
    kdMsg(kdI18n("discarded"), "ok");
  });
}

function kindleDefaults() {
  if (!confirm(kdI18n("defaultsConfirm")))
    return;

  // Back to "as built", which is where a device that has never been touched
  // sits — not to English, which would be a choice this button did not make.
  kdSet("kd-lang", "0");
  kdSet("kd-face", "0");
  var fc = document.getElementById("kd-face-custom");
  if (fc) fc.value = "";
  kdSet("kd-clock", "0");
  kdSet("kd-time", "0");
  kdSet("kd-date", "0");
  kdSet("kd-press", "0");
  kdSet("kd-dec", "1");
  kdSet("kd-refresh", "");
  kdSet("kd-follow", "1");
  kdSet("kd-clockpin", "1");
  kdSet("kd-fbink-res", "0");
  // Back to "the collector decides", which is what a device that has never
  // been touched holds — not to a shape, which would be a choice this button
  // did not make.
  kdSet("kd-layout", "0");
  kdSet("kd-page", "0");
  kdSet("kd-wpage", "0");
  kdSet("kd-rot", "0");
  kdSet("kd-prot", "-1");
  kdSet("kd-bdev", "0");
  kdSet("kd-bbar", "0");
  kdCsyncSet(1);
  kdSet("kd-wkfc", "0");
  kdSet("kd-wkst", "0");
  kdSet("kd-rulew", "0");
  kdSet("kd-outsz", "100");
  kdSet("kd-insz", "100");
  kdSet("kd-rulei", "0");
  kdSet("kd-rules", "0");
  kdSet("kd-cha", "0");
  kdSet("kd-chb", "0");

  kdShowInit = 0x1FF;  // KSHOW_ALL, and the clock
  kdBoldInit = 0;

  // The built-in layout, rebuilt from the two sensors the page is pointed at,
  // so "back to the built-in design" means the same thing for the places as it
  // does for the appearance. The last four grid places are left EMPTY on
  // purpose: a dashboard that arrives showing a metric the hardware does not
  // have is a dashboard showing a dash.
  var out = (document.getElementById("kd-outdoor-sensor") || {}).value || "";
  var inn = (document.getElementById("kd-indoor-sensor") || {}).value || "";
  if (!out && kdSensors.length) out = kdSensors[0].id;
  if (!inn && kdSensors.length) inn = kdSensors[kdSensors.length > 1 ? 1 : 0].id;

  function z(sensor, metric, flags, ink) {
    return { sensor:sensor, metric:metric, label:"", shown:"",
             flags:flags, decimals:kdAutoDec, ink:ink || 0 };
  }
  function none() { return z("", "", kdFlags.unit, 0); }

  kdZones = {
    hero: z(out, "temperature", kdFlags.bold | kdFlags.unit | kdFlags.age),
    big:  z(out, "humidity",    kdFlags.unit),
    g1:   z(out, "pressure",    kdFlags.unit | kdFlags.trend),
    g2:   z(out, "dew_point",   kdFlags.unit),
    g3:   none(), g4: none(), g5: none(), g6: none(),
    in1:  z(inn, "temperature", kdFlags.unit | kdFlags.age),
    in2:  z(inn, "humidity",    kdFlags.unit),
    in3:  z(inn, "aqi",         kdFlags.unit)
  };
  kdGroups = { out:"", in:"" };

  // THE ROWS ARE DRAWN AFTER THE PLACES ARE REPLACED, not before. Rendering
  // first left every row — the open editor's five controls, each collapsed
  // row's "balcony · temperature", the filled counts — describing the layout
  // this button had just thrown away, while the preview beside them showed the
  // new one. Touching any of those stale controls then wrote its old value
  // back into the fresh layout.
  //
  // kdLoaded=false while they are drawn, so the switches take the defaults set
  // above rather than what is still checked in the DOM.
  kdLoaded = false;
  kdRenderZones();
  kdLoaded = true;

  kindleTouched();
  kdMsg(kdI18n("defaultsDone"), "ok");
}

// ── The reader's own scripts, updated through this collector ───────────────
//
// docs/KINDLE_UPDATE.md. One package on the SD card, offered or not, and the
// readers that have fetched a page lately with the version each one runs.
// Separate from the appearance above: nothing here is part of Save, and every
// button acts at once.

var kdPkg = null;          // last GET /api/kindle/pkg, or null
var kdPkgTimer = null;
var kdPkgBusy = false;     // an upload is in flight
var kdPkgSeq = 0;          // the latest kdPkgLoad(); older answers are dropped

// The reasons the collector and the readers give, by their words.
var KD_PKG_ERRS = {
  no_sd: 1, busy: 1, no_pkg: 1, write_failed: 1, not_package: 1, bad_entry: 1,
  bad_path: 1, bad_version: 1, missing_files: 1, truncated: 1, too_big: 1,
  download: 1, size: 1, md5: 1, version: 1, syntax: 1, unpack: 1, write: 1,
  bad_offer: 1, no_md5sum: 1
};

function kdPkgWhy(why) {
  return KD_PKG_ERRS[why] ? kdI18n("pkgErr_" + why) : String(why || "?");
}

function kdPkgKb(n) {
  return Math.round((n || 0) / 1024) + " KB";
}

function kdPkgAgo(s) {
  s = s || 0;
  if (s < 90) return kdI18n("pkgAgoS", { n: s });
  if (s < 5400) return kdI18n("pkgAgoM", { n: Math.round(s / 60) });
  return kdI18n("pkgAgoH", { n: Math.round(s / 3600) });
}

function kdPkgActive() {
  if (!kdPkg || !kdPkg.offer) return false;
  return (kdPkg.readers || []).some(function (r) {
    return r.st === "pending" || r.st === "sending";
  });
}

// ONLY THE LATEST ANSWER IS DRAWN. While a package is offered the card is
// reread every five seconds, and the collector answers that read slowly while
// it is taking an upload — so it used to land after the read the upload made,
// draw the old package as still stored and offered, and stop following (the
// new one is not offered, so nothing is "active"). The upload looked as if it
// had not happened until it was made a second time.
function kdPkgLoad() {
  if (kdPkgTimer) { clearTimeout(kdPkgTimer); kdPkgTimer = null; }
  var seq = ++kdPkgSeq;
  return fetchWithTimeout("/api/kindle/pkg", {}, 15000)
    .then(function (r) {
      if (r.status === 404) return null;
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    })
    .then(function (d) {
      if (seq !== kdPkgSeq) return;
      // A build without it answers 404; anything that is not this object
      // is treated the same way rather than drawn half.
      kdPkg = (d && typeof d.sd === "boolean") ? d : null;
      kdPkgRender();
      kdPkgSchedule();
    })
    .catch(function () { if (seq === kdPkgSeq) kdPkgSchedule(); });
}

// While a reader is working towards the package, follow it; otherwise the
// page is only reread when somebody presses something.
function kdPkgSchedule() {
  if (kdPkgTimer) { clearTimeout(kdPkgTimer); kdPkgTimer = null; }
  if (!kdPkgActive()) return;
  kdPkgTimer = setTimeout(function () {
    kdPkgTimer = null;
    // Not during an upload: it rereads the card itself when it is done.
    if (kdPkgBusy) { kdPkgSchedule(); return; }
    if (currentPage === "settings_kindle") kdPkgLoad();
  }, 5000);
}

function kdPkgRender() {
  var card = document.getElementById("kd-card-pkg");
  var box = document.getElementById("kd-pkg");
  if (!card || !box) return;
  // style.display, not the hidden attribute: .card and .btn set their own
  // display, which wins over [hidden].
  if (!kdPkg) { card.style.display = "none"; return; }
  card.style.display = "";
  var p = kdPkg.pkg;
  var html = "";
  if (!kdPkg.sd) {
    html += "<p class='hint'>" + kdEsc(kdI18n("pkgNoSd")) + "</p>";
  } else if (!p) {
    html += "<p class='hint'>" + kdEsc(kdI18n("pkgNone")) + "</p>";
  } else {
    html += "<p class='hint'>" + kdEsc(kdI18n("pkgStored", {
      ver: p.ver, size: kdPkgKb(p.size)
    })) + " " + kdEsc(kdI18n(kdPkg.offer ? "pkgOffered" : "pkgNotOffered")) + "</p>";
  }
  var rs = kdPkg.readers || [];
  if (rs.length) {
    html += "<table class='ftable' id='kd-pkg-readers'><thead><tr>" +
      "<th>" + kdEsc(kdI18n("pkgReader")) + "</th>" +
      "<th>" + kdEsc(kdI18n("pkgRuns")) + "</th>" +
      "<th>" + kdEsc(kdI18n("pkgState")) + "</th>" +
      "<th>" + kdEsc(kdI18n("pkgSeen")) + "</th></tr></thead><tbody>";
    rs.forEach(function (r) {
      var st = kdI18n("pkgSt_" + (r.st || "idle"));
      if (r.st === "failed") st += " — " + kdPkgWhy(r.err);
      html += "<tr data-st='" + kdEsc(r.st || "") + "'><td>" + kdEsc(r.ip) + "</td><td>" +
        kdEsc(r.ver || kdI18n("pkgUnknownVer")) + "</td><td>" + kdEsc(st) + "</td><td>" +
        kdEsc(kdPkgAgo(r.seen)) + "</td></tr>";
    });
    html += "</tbody></table>";
  } else {
    html += "<p class='hint'>" + kdEsc(kdI18n("pkgNoReaders")) + "</p>";
  }
  box.innerHTML = html;

  var badge = document.getElementById("kd-pkg-badge");
  if (badge) {
    badge.textContent = p ? p.ver : "";
    badge.className = "badge " + (kdPkg.offer ? "ok" : "dim");
  }
  var set = function (id, show, on) {
    var el = document.getElementById(id);
    if (!el) return;
    el.style.display = show ? "" : "none";
    el.disabled = !on || kdPkgBusy;
  };
  set("kd-pkg-upload", true, kdPkg.sd);
  set("kd-pkg-offer", !!p && !kdPkg.offer, kdPkg.sd);
  set("kd-pkg-stop", !!p && kdPkg.offer, kdPkg.sd);
  set("kd-pkg-delete", !!p, kdPkg.sd);
}

function kindlePkgAction(action) {
  if (action === "delete" && !confirm(kdI18n("pkgDeleteConfirm"))) return;
  var body = "action=" + encodeURIComponent(action);
  return postWithCsrf("/api/kindle/pkg", {
    body: body,
    headers: { "Content-Type": "application/x-www-form-urlencoded" }
  })
    .then(function (r) {
      return r.json().catch(function () { return null; }).then(function (d) {
        if (r.status >= 400 || !d || d.ok === false)
          throw new Error(kdPkgWhy((d && d.error) || "HTTP " + r.status));
        return d;
      });
    })
    .then(function () {
      kdMsg(kdI18n(action === "offer" ? "pkgOfferedMsg" :
                   action === "stop" ? "pkgStoppedMsg" : "pkgDeletedMsg"), "ok");
      return kdPkgLoad();
    })
    .catch(function (e) {
      kdMsg(kdI18n("pkgFailed", { why: (e && e.message) || "net" }), "err");
    });
}

function kindlePkgChoose() {
  var f = document.getElementById("kd-pkg-file");
  if (f && !kdPkgBusy) f.click();
}

function kindlePkgPick() {
  var el = (this && this.nodeType === 1) ? this : document.getElementById("kd-pkg-file");
  if (!el || !el.files || !el.files[0]) return;
  var file = el.files[0];
  el.value = "";   // the same file again must fire change again
  kdPkgSend(file, null, false);
}

// An XHR rather than fetch, for the upload's progress. The same shape as the
// node firmware upload (nodes.js ndFwSend).
function kdPkgSend(file, token, isRetry) {
  if (!token && !isRetry) {
    return getCsrfToken().then(function (t) { kdPkgSend(file, t || "", true); });
  }
  kdPkgBusy = true;
  kdPkgRender();
  var bar = document.getElementById("kd-pkg-progress");
  var fill = bar && bar.querySelector(".ota-bar > span");
  var pct = bar && bar.querySelector(".ota-pct");
  if (bar) bar.style.display = "";
  var done = function () {
    kdPkgBusy = false;
    if (bar) bar.style.display = "none";
    kdPkgRender();
  };
  var fd = new FormData();
  fd.append("pkg", file, file.name);
  var xhr = new XMLHttpRequest();
  xhr.upload.onprogress = function (e) {
    if (!e.lengthComputable) return;
    var n = Math.round(e.loaded * 100 / e.total);
    if (fill) fill.style.width = n + "%";
    if (pct) pct.textContent = n + "%";
  };
  xhr.onerror = function () {
    done();
    kdMsg(kdI18n("pkgFailed", { why: "net" }), "err");
  };
  xhr.onload = function () {
    if (xhr.status === 403 && token !== "" && !kdPkgSend._retried) {
      window.__csrfToken = null;
      kdPkgSend._retried = true;
      return getCsrfToken().then(function (t) { kdPkgSend(file, t || "", true); });
    }
    kdPkgSend._retried = false;
    var d = null;
    try { d = JSON.parse(xhr.responseText); } catch (e) { /* not JSON */ }
    done();
    if (xhr.status === 200 && d && d.ok) {
      kdMsg(kdI18n("pkgUploaded", { ver: d.ver || "", size: kdPkgKb(d.size) }), "ok");
    } else {
      kdMsg(kdI18n("pkgFailed", { why: kdPkgWhy((d && d.error) || "HTTP " + xhr.status) }), "err");
    }
    kdPkgLoad();
  };
  xhr.open("POST", "/api/kindle/pkg/upload" + (token ? "?csrf=" + encodeURIComponent(token) : ""));
  xhr.send(fd);
}

function kindleInit() {
  kdTabInit();
  kdPkgLoad();
  fetchWithTimeout("/api/sensors", {}, 10000)
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(function (d) {
      kdSensors = (d && d.sensors) ? d.sensors : [];
      var options = "";
      kdSensors.forEach(function (s) {
        options += '<option value="' + esc(s.id) + '">' + esc(kdSensorLabel(s.id)) +
                   "</option>";
      });
      var outSel = document.getElementById("kd-outdoor-sensor");
      var inSel = document.getElementById("kd-indoor-sensor");
      var dflt = function (key) {
        return '<option value="" data-i18n="kindle.' + key + '">' + esc(kdI18n(key)) + "</option>";
      };
      if (outSel) outSel.innerHTML = dflt("defaultOutdoor") + options;
      if (inSel) inSel.innerHTML = dflt("defaultIndoor") + options;
    })
    .catch(function () {})
    // One after the other: a C3 answers three at once from very little heap.
    .finally(function () { kindleRefresh().then(kdLiveLoad); });

  // The panel is drawn at 600 px and scaled to the column it is in, so it has
  // to be re-fitted when that column changes width. Registered once.
  if (!kindleInit._fit) {
    kindleInit._fit = true;
    window.addEventListener("resize", kdFitPreview);
  }
}

// Through the dispatcher's allowlist, not on window: core.js routes every
// data-click and data-change through Handlers so injected markup cannot reach
// an arbitrary global, and a handler that is only global is a dead button.
// The zone rows, the panel and the cadence/layout sentences are built as
// strings — their wording comes from kdZoneText()/kdI18n() at render time
// (NOT kdT(), which draws text on the panel), so I18n.apply()'s data-i18n
// walk cannot reach them and they have to be redrawn. From the working
// copy, never re-fetched, so a language switch cannot discard unsaved edits.
document.addEventListener("i18n:change", function () {
  if (!kdLoaded || !document.getElementById("kd-zones")) return;
  kdRenderZones();
  kdRenderPreview();
  kdCadenceRender();
  kdLayoutRender();
  kdCsyncRender();
  kdDirtyRefresh();
  kdPkgRender();
  kdBuiltLabels();
});

registerHandlers({
  kindleRefresh: kindleRefresh,
  kindleSave: kindleSave,
  kindleDiscard: kindleDiscard,
  kindleDefaults: kindleDefaults,
  kindleJump: kindleJump,
  kindleZoneOpen: kindleZoneOpen,
  kindleTouched: kindleTouched,
  kindleCadence: kindleCadence,
  kindleProbe: kindleProbe,
  kindleFaceChanged: kindleFaceChanged,
  kindleSlotEdit: kindleSlotEdit,
  kindleSlotFlag: kindleSlotFlag,
  kindleSlotClear: kindleSlotClear,
  kindleGroupEdit: kindleGroupEdit,
  kindlePkgAction: kindlePkgAction,
  kindlePkgChoose: kindlePkgChoose,
  kindlePkgPick: kindlePkgPick
});
