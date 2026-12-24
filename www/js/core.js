/**
 * /www/js/core.js  –  Water Logger SPA – core runtime  v4.1.5
 *
 * Module split (loaded in this order from index.html):
 *   1. core.js     – globals, bootstrap, /api/status, theme, routing, utils,
 *                    settingsSave, restart popup
 *   2. pages.js    – dashboard, files, live
 *   3. settings.js – every settings sub-page, changelog, OTA update
 *   4. sensors.js  – sensors grid, Core Logic editor, platform_config IO,
 *                    settings import/export
 *
 * No bundler, no module system: every file is a plain script in the same
 * global scope, ordered by load. Each file has its own "use strict".
 *
 * Architecture:
 *   – On load: fetch /api/status + /export_settings, apply theme, route to hash page
 *   – Pages are hidden/shown via class toggling; partials lazy-loaded from /pages/
 *   – Live page prefers SSE /api/events with polling fallback
 *   – Footer refreshes boot+heap from live channel; chip/version from /api/status
 *   – Form saves use fetch() to /save_* endpoints
 *   – Settings pages load config from /export_settings (full nested objects)
 */

"use strict";

// ============================================================================
// FETCH WITH TIMEOUT (R13 4.8)
// ============================================================================
// At most FETCH_MAX requests to the device are in flight; the rest wait in
// order. Every connection costs the device ~9 KB of heap (it closes each one
// after the reply), and a page load asking five things at once ran a C3 out:
// /api/latest came back as a 200 with no body.
// - The timeout runs from the call, queue wait included: while the device is
//   stalled, polls that expire in the queue drop out instead of piling up
//   and reaching it as a burst of stale requests when it is back.
// - A slot is held until the body has arrived, not just the headers (a log
//   download streams for seconds), read from a clone so the caller's own
//   reading is untouched. A body that never ends frees it after the timeout.
// - A GET answered 503 (the device had no heap for the reply) is asked once
//   more after its Retry-After, so no caller mistakes "busy" for "offline".
var FETCH_MAX = 3;
var _fetchActive = 0;
var _fetchQueue = [];
function _fetchPump() {
  while (_fetchActive < FETCH_MAX && _fetchQueue.length) _fetchQueue.shift().run();
}
function _fetchQueued(url, opts, timeoutMs) {
  var ms = timeoutMs || 15000;
  return new Promise(function (resolve, reject) {
    var ctrl = new AbortController();
    var job = { run: null };
    var t = setTimeout(function () {
      var i = _fetchQueue.indexOf(job);
      if (i >= 0) _fetchQueue.splice(i, 1);    // still waiting: never sent
      ctrl.abort();
      if (i >= 0) reject(new DOMException("timed out in queue", "AbortError"));
    }, ms);
    job.run = function () {
      _fetchActive++;
      var freed = false;
      function free() {
        if (freed) return;
        freed = true; _fetchActive--; _fetchPump();
      }
      var o = Object.assign({}, opts, { signal: ctrl.signal });
      fetch(url, o).then(function (r) {
        clearTimeout(t);
        var guard = setTimeout(free, ms);
        try { r.clone().arrayBuffer().catch(function () {}).then(function () { clearTimeout(guard); free(); }); }
        catch (e) { clearTimeout(guard); free(); }
        resolve(r);
      }, function (e) { clearTimeout(t); free(); reject(e); });
    };
    _fetchQueue.push(job);
    _fetchPump();
  });
}
function fetchWithTimeout(url, opts, timeoutMs) {
  opts = opts || {};
  var isGet = !opts.method || String(opts.method).toUpperCase() === "GET";
  return _fetchQueued(url, opts, timeoutMs).then(function (r) {
    if (r.status !== 503 || !isGet) return r;
    var s = parseInt(r.headers.get("Retry-After"), 10);
    var wait = Math.min(isNaN(s) ? 1 : Math.max(s, 0), 5) * 1000;
    return new Promise(function (res) { setTimeout(res, wait); })
      .then(function () { return _fetchQueued(url, opts, timeoutMs); });
  });
}
window.fetchWithTimeout = fetchWithTimeout;

// ── Sidebar stats: connection tint + RAM chip ──────────────────────────────
// The connection state tints the whole stats group (#sstat-group): every
// successful/failed round-trip through the shared fetch helpers reports
// here, and so does the SSE channel in pages.js. The RAM chip shows used /
// total heap (from /api/status and the live channel, via updateFooter);
// while the device is unreachable it says "Offline" instead of a stale heap
// figure, and with no heap reading yet it falls back to "Online". Each chip
// carries its own level colour, set by _sstatLevel().
var _connOnline = null;
var _ramText = "";
// "a/b KB" or "a/b MB": short enough for a half-width chip.
// Compact "used/total UNIT" for the half-width sidebar chips: one decimal
// only below 10, no space before the unit ("1.2/120MB", "184/250KB"), so
// both chips of a row keep their half of the sidebar.
// ── Sparklines that sweep in ────────────────────────────────────────────────
// A sparkline is drawn in from oldest to newest the first time a series is
// shown on a page: the answers come in at their own pace, and a line that
// sweeps in reads as the page drawing it, not as a page that stalls. A page
// drawn again mid-sweep (a refresh, the sensor list arriving) carries the
// sweep on from where it had got to; after that, and for a browser asked for
// less motion, the line is drawn whole. Overview and Sensors share it.
var SPARK_SWEEP_MS = 700;
var _sparkBegun = {}, _sparkClipN = 0;
function _sparkReducedMotion() {
  try { return !!(window.matchMedia && window.matchMedia("(prefers-reduced-motion: reduce)").matches); }
  catch (e) { return false; }
}
// `inner` is the svg's markup (viewBox 0 0 100 36); `key` names the series.
// How often the Overview and Sensors pages read again, in seconds (0 = off).
// Chosen in the Overview's Customize bar, per browser; never under 5 s, as
// every round is a request the device answers from a small heap.
var AUTO_REFRESH_KEY = "esp32logger.overview.autoRefresh";
var AUTO_REFRESH_MIN_S = 5;
function autoRefreshSeconds() {
  var v = 0;
  try { v = parseInt(localStorage.getItem(AUTO_REFRESH_KEY), 10) || 0; } catch (e) {}
  return v > 0 ? Math.max(AUTO_REFRESH_MIN_S, v) : 0;
}

// The span a sparkline is drawn over: the 5th to the 95th percentile of its
// values, so one reading far from the rest (a dip while IAQ calibrates after
// a restart) does not press the whole hour flat against the top. Points past
// it are drawn at the edge. The ↓/↑ labels still give the true low and high.
function sparkRange(ys) {
  var s = ys.slice().sort(function (a, b) { return a - b; }), n = s.length;
  if (n < 10) return { lo: s[0], hi: s[n - 1] };
  return { lo: s[Math.floor(0.05 * (n - 1))], hi: s[Math.ceil(0.95 * (n - 1))] };
}
// v's place in [lo, lo + range] as 0..1, held to the ends.
function sparkK(v, lo, range) {
  return range > 1e-9 ? Math.max(0, Math.min(1, (v - lo) / range)) : 0.5;
}

function sparkDraw(svg, key, inner) {
  if (!svg) return;
  if (!_sparkBegun[key]) _sparkBegun[key] = Date.now();
  var begun = _sparkBegun[key];
  var raf = window.requestAnimationFrame;
  if (!raf || Date.now() - begun >= SPARK_SWEEP_MS || _sparkReducedMotion()) {
    svg.innerHTML = inner;
    return;
  }
  var id = "spc" + (++_sparkClipN);
  svg.innerHTML = '<defs><clipPath id="' + id + '"><rect x="0" y="0" width="0" height="36"></rect>' +
                  '</clipPath></defs><g clip-path="url(#' + id + ')">' + inner + "</g>";
  var rect = svg.querySelector("clipPath rect");
  var t0 = null, ahead = Math.max(0, Date.now() - begun);
  raf(function step(t) {
    if (t0 === null) t0 = t - ahead;
    var k = Math.max(0, Math.min(1, (t - t0) / SPARK_SWEEP_MS));
    k = 1 - Math.pow(1 - k, 3);                      // ease out
    rect.setAttribute("width", (100 * k).toFixed(2));
    if (k < 1) raf(step);
  });
}

function _fmtNum(v) { return v < 10 ? v.toFixed(1) : String(Math.round(v)); }
function _fmtPair(a, total) {
  if (total < 1048576) {
    return Math.round(a / 1024) + "/" + Math.round(total / 1024) + "KB";
  }
  if (total < 1073741824) {
    return _fmtNum(a / 1048576) + "/" + _fmtNum(total / 1048576) + "MB";
  }
  return _fmtNum(a / 1073741824) + "/" + _fmtNum(total / 1073741824) + "GB";
}
function _connLabelSync() {
  var label = document.getElementById("sstat-conn-label");
  if (!label || (_connOnline === null && !_ramText)) return;
  var t = window.I18n ? function (k) { return I18n.t(k); }
                      : function (k) { return k === "chrome.online" ? "Online" : "Offline"; };
  if (_connOnline === false) label.textContent = t("chrome.offline");
  else label.textContent = _ramText || t("chrome.online");
}
function setConnState(ok) {
  ok = !!ok;
  if (_connOnline === ok) return;
  _connOnline = ok;
  var group = document.getElementById("sstat-group");
  if (group) {
    group.classList.toggle("ok", ok);
    group.classList.toggle("err", !ok);
  }
  _connLabelSync();
}

// Level colour of one sidebar chip: "ok" | "info" | "warn" | "err", or ""
// for neutral. Pale tints in style.css (.sstat.lv-*), both themes.
function _sstatLevel(id, lv) {
  var el = document.getElementById(id);
  if (!el) return;
  ["ok", "info", "warn", "err"].forEach(function (k) {
    el.classList.toggle("lv-" + k, k === lv);
  });
}
// Keep the sidebar chips current on pages that never re-read /api/status
// (Wi-Fi signal and storage come only from there): one small request a
// minute while the tab is visible. It also reports the connection state.
setInterval(function () {
  if (document.hidden) return;
  getStatus({ maxAgeMs: 30000 })
    .then(function (d) { if (d) updateFooter(d); })
    .catch(function () {});
}, 60000);

// Chip tooltip carries the value: with the sidebar collapsed to a rail
// only the icons (and their colours) are visible.
function _sstatTitle(id, text) {
  var el = document.getElementById(id);
  if (el) el.title = text;
}

// Used-fraction levels, the Files page's usage bar thresholds (amber from
// 70 %) plus red from 85 %, where the Live page's meters turn amber.
function _usedLevel(used, total) {
  var pct = used / total * 100;
  return pct >= 85 ? "err" : pct >= 70 ? "warn" : "ok";
}
window.setConnState = setConnState;

// Same single-flight pattern for /api/sensors — three call sites all want
// the same payload (Overview Diagnostics card, the Sensors page grid, and
// the Sensor-chart metric dropdown).  Default 5 s cache window.
var _sensorsCache    = null;
var _sensorsFetchedAt = 0;
var _sensorsInflight  = null;
function getSensors(opts) {
  opts = opts || {};
  var maxAge = (opts.maxAgeMs !== undefined) ? opts.maxAgeMs : 5000;
  var now = Date.now();
  if (_sensorsCache && _sensorsFetchedAt && (now - _sensorsFetchedAt) < maxAge) {
    return Promise.resolve(_sensorsCache);
  }
  if (_sensorsInflight) return _sensorsInflight;
  _sensorsInflight = fetchWithTimeout("/api/sensors", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (data) {
      _sensorsCache = data;
      _sensorsFetchedAt = Date.now();
      setConnState(true);
      return data;
    })
    .catch(function (e) { setConnState(false); return Promise.reject(e); })
    .finally(function () { _sensorsInflight = null; });
  return _sensorsInflight;
}
window.getSensors = getSensors;

// getStatus({maxAgeMs}) — single-flight cache around /api/status.
// Many pages (5 settings sub-pages + 2 IoT-extensions sites) all call the
// same endpoint within seconds of each other.  This funnels them through
// a shared cache + dedupe so the ESP only answers once per `maxAgeMs`
// window.  Default is 5 s — small enough that no UI feels stale, large
// enough to collapse a settings-sub-page navigation burst into one round
// trip.  Pass {maxAgeMs:0} to force-refresh.
function getStatus(opts) {
  opts = opts || {};
  var maxAge = (opts.maxAgeMs !== undefined) ? opts.maxAgeMs : 5000;
  var now = Date.now();
  if (ST && _stFetchedAt && (now - _stFetchedAt) < maxAge) {
    return Promise.resolve(ST);
  }
  if (_stInflight) return _stInflight;
  _stInflight = fetchWithTimeout("/api/status", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (data) {
      ST = data;
      _stFetchedAt = Date.now();
      setConnState(true);
      return data;
    })
    .catch(function (e) { setConnState(false); return Promise.reject(e); })
    .finally(function () { _stInflight = null; });
  return _stInflight;
}
window.getStatus = getStatus;

// An hour of one series as {data: [{v}, …]}. Series asked for in the same turn
// go out together on the next one, as few /api/sparks requests as they fit in:
// the Overview and the Sensors page share it.
//
// An answer is reused for a minute: the Overview's deck is drawn more than
// once while the page loads (the sensor list arriving re-renders it), and its
// cards and the Sensors page show the same series.
var _sparkBatch = null;
var SPARK_BATCH_MAX = 12;   // the device's limit per request
var _sparkCache = {};
var SPARK_REUSE_MS = 60000;
function sparkSeries(sensorId, metric) {
  var key = sensorId + "::" + metric, hit = _sparkCache[key];
  if (hit && Date.now() - hit.at < SPARK_REUSE_MS) return hit.p;
  if (!_sparkBatch) {
    var now = Math.floor(Date.now() / 1000);
    _sparkBatch = { from: now - 3600, to: now, items: [] };
    setTimeout(_sparkFlush, 0);
  }
  var b = _sparkBatch;
  var p = new Promise(function (resolve, reject) {
    b.items.push({ sensor: sensorId, metric: metric, resolve: resolve, reject: reject });
  });
  _sparkCache[key] = { at: Date.now(), p: p };
  p.catch(function () { if (_sparkCache[key] && _sparkCache[key].p === p) delete _sparkCache[key]; });
  return p;
}
function _sparkFlush() {
  var b = _sparkBatch;
  _sparkBatch = null;
  if (!b) return;
  for (var i = 0; i < b.items.length; i += SPARK_BATCH_MAX) {
    _sparkSend(b.from, b.to, b.items.slice(i, i + SPARK_BATCH_MAX));
  }
}
function _sparkSend(from, to, items) {
  var s = items.map(function (it) {
    return encodeURIComponent(it.sensor) + ":" + encodeURIComponent(it.metric);
  }).join(",");
  fetchWithTimeout("/api/sparks?s=" + s + "&from=" + from + "&to=" + to + "&limit=40", {}, 8000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (res) {
      var by = {};
      (res && Array.isArray(res.series) ? res.series : []).forEach(function (se) {
        by[se.sensor + "::" + se.metric] = se.v;
      });
      items.forEach(function (it) {
        var v = by[it.sensor + "::" + it.metric];
        // A series left out of the answer is one whose name the device
        // will not echo (a space, a letter outside ASCII): that one asks
        // /api/data on its own, as every card did before.
        if (!Array.isArray(v)) {
          fetchWithTimeout("/api/data?sensor=" + encodeURIComponent(it.sensor) +
              "&metric=" + encodeURIComponent(it.metric) + "&from=" + from + "&to=" + to +
              "&agg=raw&mode=lttb&limit=40", {}, 8000)
            .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
            .then(it.resolve, it.reject);
          return;
        }
        // The shape the drawing below reads, as /api/data gives it.
        it.resolve({ data: v.map(function (x) { return { v: x }; }) });
      });
    })
    .catch(function (e) { items.forEach(function (it) { it.reject(e); }); });
}

// ============================================================================
// GLOBALS
// ============================================================================
var ST = {}; // cached /api/status payload
var CFG = {}; // cached /export_settings payload
var _stFetchedAt = 0;     // ms epoch when ST was last filled
var _stInflight  = null;  // dedupe concurrent callers
var dbChart = null; // uPlot instance on dashboard
var dbRawData = null; // raw log text for dashboard; null = not loaded ("" is an empty file)
var dbFilteredData = []; // filtered, parsed rows
var liveTimer = null; // live page polling interval (fallback)
var liveES    = null; // live page EventSource (preferred transport)
var liveLogsTimer = null; // live logs interval
var currentPage = ""; // active page id (without 'page-' prefix)
var currentFilesDir = "/";
var currentFilesStorage = "internal";
var filesEditMode = false;
var netScanRetries = 0;
var changelogLoaded = false;

// ============================================================================
// EVENT DISPATCHER  (Pass 4 A4: replaces inline on* handlers)
// ----------------------------------------------------------------------------
// Markup convention:
//   <button data-click="dbExportCSV">…</button>
//   <input  data-change="dbApplyFilters">…
//   <form   data-submit="settingsSaveForm" data-save-url="/save_hardware"
//           data-save-restart>…</form>
//   <button data-click="filesDelete" data-args='["/foo.txt"]'>🗑️</button>
//   <img    data-error="hideParent">
//
// Arguments come from the optional `data-args` JSON array. If absent, the
// handler is called as fn(event), with `this` bound to the delegated element.
// Functions are looked up on `window`. A returned false => preventDefault().
// A small set of built-ins (hideParent, navPage, settingsSaveForm) handles
// the patterns previously done as inline JS.
// ============================================================================
// How a data log sensor column's readings in one interval become its value
// ("a" in datalog.sensorCols) — DatalogAgg in src/storage/DatalogFormat.h,
// in the same order. One list for the Data log page, which sets it, and the
// Sensors page's chart, which groups its buckets by it. "avg" is what a
// column without "a" means.
var DATALOG_AGGS = ["avg", "min", "max", "last", "sum"];
function datalogAggLabel(a) {
  if (DATALOG_AGGS.indexOf(a) < 0) a = "avg";
  return window.I18n ? I18n.t("settingsPages.dlAgg_" + a) : a;
}

// Handlers registry — whitelist of functions callable via data-click / data-change /
// data-input / data-submit / data-error / data-backdrop-fn.  Using a dedicated map
// (instead of window[name]) closes a CSP-adjacent risk: if HTML injection ever lands
// in a sensor id / file name / etc., the injected data-click can still only invoke a
// function the application explicitly enrolled here.  Each JS module calls
// registerHandlers({...}) to add its public entries; anything else is un-callable.
var Handlers = Object.create(null);
function registerHandlers(obj) {
  for (var k in obj) if (typeof obj[k] === "function") Handlers[k] = obj[k];
}

// Where the mouse went down and up last. Marking text in a field and letting go
// outside it makes the browser send a click to whatever holds both ends: the
// backdrop, or a row that opens and closes.
var _press = { down: null, up: null, moved: false };
document.addEventListener("mousedown", function (ev) {
  _press = { down: ev.target, up: null, moved: false, x: ev.clientX, y: ev.clientY };
}, true);
document.addEventListener("mouseup", function (ev) {
  _press.up = ev.target;
  _press.moved = Math.abs(ev.clientX - _press.x) + Math.abs(ev.clientY - _press.y) > 4;
}, true);

// Whether a click was on the backdrop `el` itself, pressed and let go there.
// ev.detail is 0 for a click that no mouse made.
function clickedBackdrop(ev, el) {
  return ev.target === el && (!ev.detail || (_press.down === el && _press.up === el));
}

// Whether a click only ended a drag that marked text.
function _clickEndsMarking(ev) {
  return ev.detail > 0 && _press.moved && String(window.getSelection() || "") !== "";
}

function _dispatchEvent(eventName) {
  return function (ev) {
    // closest() stops at the NEAREST ancestor — outer ancestors with the same
    // data-* attribute are intentionally shadowed (single-fire bubble policy).
    var t = ev.target.closest("[data-" + eventName + "]");
    if (!t) return;
    if (eventName === "click" && !/^(BUTTON|A)$/.test(t.tagName) && _clickEndsMarking(ev)) return;
    var name = t.getAttribute("data-" + eventName);
    var fn = Handlers[name];
    if (typeof fn !== "function") {
      console.warn("_dispatchEvent: no handler registered for", JSON.stringify(name), "on", t);
      return;
    }
    var args;
    var raw = t.getAttribute("data-args");
    if (raw) {
      try {
        if (raw.length > 4096) { console.warn("data-args too large on", t); return; }
        args = JSON.parse(raw);
        // Accept a scalar/object for convenience (data-args="5" or '{"x":1}')
        // by wrapping it; fn.apply strictly requires an array.
        if (args !== null && !Array.isArray(args)) args = [args];
      } catch (e) { console.warn("bad data-args on", t, raw); args = []; }
    }
    var result = args ? fn.apply(t, args) : fn.call(t, ev);
    if (result === false) ev.preventDefault();
  };
}

function installEventDispatcher() {
  ["click", "change", "input"].forEach(function (name) {
    document.addEventListener(name, _dispatchEvent(name));
  });
  // Every form submit in this app is AJAX; preventDefault unconditionally so
  // handlers don't each have to remember to block the native POST navigation.
  document.addEventListener("submit", function (ev) {
    if (!ev.target.closest("[data-submit]")) return;
    ev.preventDefault();
    _dispatchEvent("submit")(ev);
  }, true);
  // onerror does not bubble: wire direct listeners on every [data-error] node
  // present at bootstrap. Nodes added later via innerHTML miss this wiring;
  // re-run wireLateErrorHandlers() after any such injection.
  wireLateErrorHandlers(document);
}

function wireLateErrorHandlers(root) {
  (root || document).querySelectorAll("[data-error]").forEach(function (el) {
    if (el._dataErrorWired) return;
    var fn = Handlers[el.getAttribute("data-error")];
    if (typeof fn === "function") {
      el.addEventListener("error", fn);
      el._dataErrorWired = true;
    }
  });
}

// Submit handler for settings forms with data-save-url / data-save-restart.
// Replaces the old onsubmit="settingsSave(event,'/save_x',this,true)" pattern.
function settingsSaveForm(ev) {
  var f = ev.target;
  settingsSave(
    ev,
    f.getAttribute("data-save-url"),
    f,
    f.hasAttribute("data-save-restart")
  );
}

// Hide the element's grandparent — used by images whose card should
// disappear if the image fails to load.
function hideParent(ev) {
  var el = ev.target;
  if (el && el.parentElement && el.parentElement.parentElement) {
    el.parentElement.parentElement.style.display = "none";
  }
}

// Sidebar/header nav link → returns false so dispatcher calls preventDefault.
function navPage() { return nav(this); }

// Submit the containing form. Replaces onchange="this.form.submit()".
// Note: programmatic .submit() skips submit event listeners, so we dispatch
// a proper 'submit' event to go through our dispatcher.
function submitParentForm() {
  var f = this.form || (this.closest && this.closest("form"));
  if (f) f.dispatchEvent(new Event("submit", { cancelable: true, bubbles: true }));
}

// Popup helpers. Replace inline style="display:flex/none" mutation.
// Named hidePopup (not closePopup) because settings.js defines its own
// zero-arg closePopup() tied to id="popup" that we don't want to shadow.
var LEGAL_POPUP_IDS = ["restartPopup", "popup", "movePopup", "sensorPopup"];
function showPopup(id) {
  if (LEGAL_POPUP_IDS.indexOf(id) === -1) { console.warn("showPopup: unknown id", id); return; }
  var el = document.getElementById(id); if (!el) return;
  if (id === "restartPopup" && !_rWaiting) restartAsk();
  el.style.display = "flex";
  // Move focus into the dialog (WCAG 2.4.3) — first field, else first button.
  var f = el.querySelector("input:not([type=hidden]), select, textarea") ||
          el.querySelector("button");
  if (f) f.focus();
}
function hidePopup(id) {
  if (LEGAL_POPUP_IDS.indexOf(id) === -1) { console.warn("hidePopup: unknown id", id); return; }
  var el = document.getElementById(id); if (el) el.style.display = "none";
}

// Backdrop click-to-close. Attach to the .popup-overlay. The default action
// hides the overlay; if data-backdrop-fn is set, that window-level function is
// called instead (e.g. sapClose, sepClose which reset state as well as hide).
function backdropClose(ev) {
  if (!clickedBackdrop(ev, this)) return;
  var fn = this.getAttribute("data-backdrop-fn");
  if (fn && typeof Handlers[fn] === "function") Handlers[fn]();
  else this.style.display = "none";
}

// ============================================================================
// BOOTSTRAP
// ============================================================================
window.addEventListener("DOMContentLoaded", function () {
  installEventDispatcher();
  Promise.all([
    fetchWithTimeout("/api/status")
      .then(function (r) {
        setConnState(r.ok);
        // An error's JSON body is not a status: keep none, and ask again.
        return r.ok ? r.json() : {};
      })
      .catch(function () {
        setConnState(false);
        return {};
      }),
    fetchWithTimeout("/export_settings")
      .then(function (r) {
        return r.ok ? r.json() : {};
      })
      .catch(function () {
        return {};
      }),
  ]).then(function (results) {
    ST = results[0];
    CFG = results[1];
    // Seed the cache used by getStatus(), but only with a real answer.
    _stFetchedAt = ST.version !== undefined ? Date.now() : 0;
    applyStatus(ST);
    var hash = location.hash.replace("#", "") || homePage();
    navigateTo(hash);
  });
});

// The page an address without #page opens: the mode's own first page. It
// was "dashboard" always, which in continuous mode is hidden: the device
// served that page's /api/data and /api/latest requests, and then the mode
// switch moved on to Overview, which asked again (iot-extensions.js
// routeToModeDefault). On a C3 a page load is where the heap runs lowest.
function homePage() {
  var m = window.CFG && CFG.platform && CFG.platform.mode;
  if (!m) { try { m = localStorage.getItem("platformMode"); } catch (e) {} }
  return m === "legacy" ? "dashboard" : "overview";
}

window.addEventListener("hashchange", function () {
  var hash = location.hash.replace("#", "") || homePage();
  navigateTo(hash);
});

// ============================================================================
// STATUS  (apply theme, populate footer, header, etc.)
// ============================================================================
function applyStatus(d) {
  document.title = (d.device || "Water Logger") + " – Logger";

  // Device names
  var sn = document.getElementById("sidebarName");
  var hn = document.getElementById("headerName");
  if (sn) sn.textContent = d.device || "Water Logger";
  if (hn) hn.textContent = d.device || "Water Logger";

  // Logo
  if (d.theme && d.theme.logoSource) {
    ["sidebarLogo", "headerLogo"].forEach(function (id) {
      var el = document.getElementById(id);
      if (el) {
        el.src = d.theme.logoSource + "?v=" + Date.now();
        el.style.display = "";
      }
    });
  }

  // Favicon
  if (d.theme && d.theme.faviconPath) {
    var link =
      document.querySelector("link[rel='icon']") ||
      document.createElement("link");
    link.rel = "icon";
    link.href = d.theme.faviconPath + "?v=" + Date.now();
    document.head.appendChild(link);
  }

  // CSS custom properties (theme colors)
  if (d.theme) {
    var th = d.theme;
    // Theme class on <html> element
    var html = document.getElementById("htmlRoot");
    var m = th.mode;
    var actDark = false;

    if (html) {
      // Per-client override (set by quickThemeToggle) wins over server config
      // so the toggle is responsive without a round-trip.
      var override = null;
      try { override = localStorage.getItem("themeOverride"); } catch (e) {}
      var effective = override || (m === 0 || m === "0" ? "light"
                                : m === 1 || m === "1" ? "dark"
                                : "auto");
      html.classList.remove("theme-light", "theme-dark", "theme-auto");
      html.classList.add("theme-" + effective);
      // Keep the design-system [data-theme] attribute in sync so CSS variables
      // that use [data-theme="dark"] selectors work alongside the legacy classes.
      if (effective === "dark") {
        actDark = true;
        html.setAttribute("data-theme", "dark");
      } else if (effective === "auto") {
        actDark =
          window.matchMedia &&
          window.matchMedia("(prefers-color-scheme: dark)").matches;
        html.setAttribute("data-theme", actDark ? "dark" : "light");
        // Add listener to hot-reload if OS theme changes while in auto mode
        if (!window._actDarkListenerAppended) {
          window
            .matchMedia("(prefers-color-scheme: dark)")
            .addEventListener("change", function (e) {
              var ov = null;
              try { ov = localStorage.getItem("themeOverride"); } catch (e2) {}
              var inAuto = ov ? ov === "auto"
                              : (ST && ST.theme && (ST.theme.mode === 2 || ST.theme.mode === "2"));
              if (inAuto) applyStatus(ST);
            });
          window._actDarkListenerAppended = true;
        }
      } else {
        // effective === "light"
        html.setAttribute("data-theme", "light");
      }
      _themeUpdateToggleIcon(effective);
    }

    // Sanitize a CSS value to prevent injection via ; { } */ sequences.
    function _safeCssVal(v) {
      if (!v || typeof v !== "string") return "";
      return v.replace(/[;{}\/*]/g, "");
    }
    var vars = ":root{";
    if (th.primaryColor) vars += "--primary:" + _safeCssVal(th.primaryColor) + ";";
    if (th.secondaryColor) vars += "--secondary:" + _safeCssVal(th.secondaryColor) + ";";
    if (actDark) {
      if (th.darkBgColor) vars += "--bg:" + _safeCssVal(th.darkBgColor) + ";";
      if (th.darkTextColor) vars += "--text:" + _safeCssVal(th.darkTextColor) + ";";
    } else {
      if (th.lightBgColor) vars += "--bg:" + _safeCssVal(th.lightBgColor) + ";";
      if (th.lightTextColor) vars += "--text:" + _safeCssVal(th.lightTextColor) + ";";
    }
    vars += "}";
    var style = document.getElementById("themeVars");
    if (style) style.textContent = vars;

    // Dashboard legend dot colors — matches original inline style in .ino
    setElStyle("db-legendFF", "background", th.ffColor || "var(--ff-color)");
    setElStyle("db-legendPF", "background", th.pfColor || "var(--pf-color)");
    setElStyle(
      "db-legendOther",
      "background",
      th.otherColor || "var(--other-color)",
    );
    // Stat card text colors — matches original: style='color:%s'
    setElStyle("db-totalFF", "color", th.ffColor || "var(--ff-color)");
    setElStyle("db-totalPF", "color", th.pfColor || "var(--pf-color)");
    setElStyle("live-ffCount", "color", th.ffColor || "var(--ff-color)");
    setElStyle("live-pfCount", "color", th.pfColor || "var(--pf-color)");
  }

  // Footer — matches original .ino footer construction exactly:
  //   footer-grid:    Boot: N | <cpu>MHz | <heap free> / <heap total>
  //   footer-row:     <networkDisplay>   |  IP: <ip>
  //   footer-version: Board: <chip> – Firmware: <version>
  updateFooter(d);

  // Topbar logo-meta: chip model · IP address (matches design spec)
  var logoMeta = document.getElementById("logo-meta");
  if (logoMeta && (d.chip || d.ip)) {
    logoMeta.textContent = (d.chip || "ESP32") + " · " + (d.ip || "--");
  }

  // Mobile header
  setEl("headerNet", d.network);
  var timePart = (d.time || "").split(" ")[1] || d.time || "--:--";
  setEl("headerTime", timePart);

  // OTA page version badge
  setEl("ota-currentVer", d.version || "-");
}

// Partial footer update — called by both applyStatus() and liveUpdate()
// Only updates fields present in the supplied object
function updateFooter(d) {
  if (d.boot !== undefined && d.boot !== null) setEl("footer-boot", d.boot);
  if (d.cpu !== undefined && d.cpu !== null) {
    setEl("footer-cpu", d.cpu);
    setEl("sstat-cpu", d.cpu + " MHz");
    // 80 MHz green (low power), 160 MHz blue, faster amber.
    _sstatLevel("sstat-cpu-chip", d.cpu <= 80 ? "ok" : d.cpu <= 160 ? "info" : "warn");
    _sstatTitle("sstat-cpu-chip", "CPU " + d.cpu + " MHz");
  }
  if (d.heap !== undefined && d.heapTotal !== undefined) {
    setEl("footer-heap", fmtBytes(d.heap) + " / " + fmtBytes(d.heapTotal));
    if (d.heapTotal > 0) {
      _ramText = _fmtPair(d.heapTotal - d.heap, d.heapTotal);  // used / total, like storage
      _connLabelSync();
      _sstatLevel("sstat-conn", _usedLevel(d.heapTotal - d.heap, d.heapTotal));
      _sstatTitle("sstat-conn", "RAM " + _ramText);
    }
  }
  // sstat-storage sits under a hard-drive icon: FS usage only. The live
  // channel carries no fs fields, so it leaves the /api/status value alone
  // (heap has its own chip now).
  // getStorageInfo() reports whichever store the device logs to (LittleFS or
  // SD); a zero total means none is mounted.
  if (d.fsUsed !== undefined && d.fsTotal !== undefined) {
    var fsOk = +d.fsTotal > 0;
    var fsText = fsOk ? _fmtPair(+d.fsUsed, +d.fsTotal) : "--";
    setEl("sstat-storage", fsText);
    _sstatLevel("sstat-storage-chip", fsOk ? _usedLevel(+d.fsUsed, +d.fsTotal) : "");
    _sstatTitle("sstat-storage-chip", fsText);
  }
  // Wi-Fi signal (only /api/status carries rssi). In AP mode there is no
  // signal to judge (rssi -100), so the chip stays neutral.
  if (typeof d.rssi === "number") {
    var sta = d.wifi === "client";
    _sstatLevel("sstat-wifi-chip", !sta ? "" :
      d.rssi >= -60 ? "ok" : d.rssi >= -70 ? "info" : d.rssi >= -80 ? "warn" : "err");
    _sstatTitle("sstat-wifi-chip", (d.network ? d.network + " · " : "") + (sta ? d.rssi + " dBm" : "AP"));
  }
  if (d.network !== undefined && d.network !== null) {
    setEl("footer-net", d.network);
    setEl("sstat-wifi", d.network);
  }
  if (d.ip !== undefined && d.ip !== null) setEl("footer-ip", d.ip);
  if (d.chip !== undefined && d.chip !== null) setEl("footer-chip", d.chip);
  if (d.version !== undefined && d.version !== null)
    setEl("footer-ver", d.version);
}

// ============================================================================
// THEME (client-side override; server config is the source of truth and is
// applied by applyStatus().  This lets the user flip the theme instantly
// without waiting for a /save_theme round-trip.)
// ============================================================================
function _themeApplyOverride(mode) {
  // mode: 'light' | 'dark' | 'auto'
  var html = document.documentElement;
  html.classList.remove("theme-light", "theme-dark", "theme-auto");
  html.classList.add("theme-" + mode);
  // Keep design-system [data-theme] in sync
  var dt = mode === "dark" ? "dark"
         : mode === "light" ? "light"
         : (window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
  html.setAttribute("data-theme", dt);
  try { localStorage.setItem("themeOverride", mode); } catch (e) {}
  _themeUpdateToggleIcon(mode);
}

function _themeUpdateToggleIcon(mode) {
  var btn = document.getElementById("themeToggleBtn");
  if (!btn) return;
  // Show the icon for the mode you'd switch INTO so the affordance is obvious.
  btn.textContent = mode === "dark" ? "☀️" : (mode === "light" ? "🌓" : "🌙");
  var label = window.I18n ? I18n.t("chrome.toggleTheme") : "Toggle dark/light theme";
  btn.title = label + " (" + mode + ")";
  btn.setAttribute("aria-label", label);
}

// Public alias — other modules (command-palette, quick-settings) call this
// so the data-theme attribute, class list, localStorage, AND topbar button
// icon all update in one place (gemini review PR #108).
function setTheme(mode) {
  if (mode !== "light" && mode !== "dark" && mode !== "auto") return;
  _themeApplyOverride(mode);
}
window.setTheme = setTheme;

function quickThemeToggle() {
  var current;
  try { current = localStorage.getItem("themeOverride") || "auto"; }
  catch (e) { current = "auto"; }
  // Cycle: auto → dark → light → auto
  var next = current === "auto" ? "dark" : (current === "dark" ? "light" : "auto");
  _themeApplyOverride(next);
}

// ── Compact-density toggle (topbar) ────────────────────────────────────────
// Cycles between comfortable (default) and compact via [data-density] on
// <html>.  Mirrors the theme-toggle pattern; persists to localStorage so
// the choice survives a reload.
function quickDensityToggle() {
  var root = document.documentElement;
  var curr = root.getAttribute("data-density") || "comfortable";
  var next = curr === "compact" ? "comfortable" : "compact";
  root.setAttribute("data-density", next);
  try { localStorage.setItem("uiDensity", next); } catch (e) {}
  _densitySyncBtn(next);
}
function _densitySyncBtn(d) {
  var btn = document.getElementById("densityToggleBtn");
  if (!btn) return;
  var label = window.I18n ? I18n.t("chrome.toggleDensity") : "Toggle compact density";
  btn.title = label + " (" + d + ")";
  btn.setAttribute("aria-label", btn.title);
}

// ── Accent color picker (topbar) ───────────────────────────────────────────
// One-click popup with four swatches.  Sets [data-accent] on <html>; the
// CSS in colors_and_type already handles the rest.
function accentPickerToggle() {
  var picker = document.getElementById("accentPicker");
  if (!picker) return;
  var open = picker.classList.toggle("open");
  var btn = document.getElementById("accentPickerBtn");
  if (btn) btn.setAttribute("aria-expanded", open ? "true" : "false");
}
function setAccent(name) {
  var allowed = { cyan:1, amber:1, green:1, violet:1 };
  if (!allowed[name]) return;
  document.documentElement.setAttribute("data-accent", name);
  try { localStorage.setItem("accentColor", name); } catch (e) {}
  // Mark the active swatch
  var pop = document.querySelectorAll(".accent-swatch");
  for (var i = 0; i < pop.length; i++) {
    pop[i].classList.toggle("active", pop[i].dataset.accent === name);
  }
  // Close the popup after picking
  var picker = document.getElementById("accentPicker");
  if (picker) picker.classList.remove("open");
  var btn = document.getElementById("accentPickerBtn");
  if (btn) btn.setAttribute("aria-expanded", "false");
}

// Close accent picker on outside click
document.addEventListener("click", function (e) {
  var picker = document.getElementById("accentPicker");
  if (!picker || !picker.classList.contains("open")) return;
  if (picker.contains(e.target)) return;
  picker.classList.remove("open");
  var btn = document.getElementById("accentPickerBtn");
  if (btn) btn.setAttribute("aria-expanded", "false");
});

// theme-boot.js has set density and accent before the first paint; here the
// buttons only follow them.
(function _syncDensityAndAccent() {
  function sync() {
    _densitySyncBtn(document.documentElement.getAttribute("data-density") || "comfortable");
    var acc = document.documentElement.getAttribute("data-accent") || "cyan";
    var swatches = document.querySelectorAll(".accent-swatch");
    for (var i = 0; i < swatches.length; i++) {
      swatches[i].classList.toggle("active", swatches[i].dataset.accent === acc);
    }
  }
  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", sync);
  } else {
    sync();
  }
})();

// ── Sticky page-head shadow observer (DISABLED) ─────────────────────────────
// Page headers intentionally scroll with the content now, so the .is-stuck
// observer below is short-circuited. Kept for history; the early return makes
// it a no-op without removing the surrounding structure.
(function _stickyPageHead() {
  return; // page-head is non-sticky — observer disabled
  if (typeof IntersectionObserver === "undefined") return;
  // Re-attach observers when nav changes the active page.  We don't know
  // the exact moment .page-head is mounted, so use a MutationObserver on
  // <main> as a low-cost proxy.
  var main = document.getElementById("main-content") || document.querySelector(".main");
  if (!main) return;
  var io = null;
  function attach() {
    if (io) try { io.disconnect(); } catch (e) {}
    var heads = document.querySelectorAll(".page.active .page-head");
    if (!heads.length) return;
    io = new IntersectionObserver(function (entries) {
      entries.forEach(function (e) {
        // When the sentinel above the page-head is no longer intersecting,
        // we're scrolled past it and the head is "stuck".
        e.target.classList.toggle("is-stuck", e.intersectionRatio < 1);
      });
    }, { threshold: [1], root: main });
    Array.prototype.forEach.call(heads, function (h) { io.observe(h); });
  }
  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", attach);
  } else {
    attach();
  }
  // Re-attach when pages swap active class
  // Re-attach when pages swap active class.  Filter to .page targets only —
  // observing the full subtree fires on every pulsing badge, sensor-card
  // update, and chart tween, which is wasted work (gemini review PR #108).
  var mo = new MutationObserver(function (records) {
    for (var i = 0; i < records.length; i++) {
      var t = records[i].target;
      if (t && t.classList && t.classList.contains("page")) { attach(); return; }
    }
  });
  mo.observe(main, { attributes: true, subtree: true, attributeFilter: ["class"] });
})();

// Collapsible sidebar rail (Claude Design phase 4a).  Toggles 60px rail
// width on desktop only; mobile ignores the class since the bottom-nav
// handles navigation there.  Preference persists across reloads.
function sidebarRailToggle() {
  // Class lives on <html> so theme-boot.js can restore it pre-paint without
  // waiting for <body> (gemini review PR #47 — avoids FOUC on reload).
  var isRail = document.documentElement.classList.toggle("sidebar-rail");
  try { localStorage.setItem("esp32-sidebar-rail", isRail ? "1" : "0"); } catch (e) {}
  _sidebarRailSyncBtn(isRail);
}

// Keep the toggle button's ARIA + tooltip in sync with current state.
// Called from sidebarRailToggle() and on DOMContentLoaded so a page that
// loads already-railed (pre-paint class in theme-boot.js) still gets the
// correct "Expand" labels.
function _sidebarRailSyncBtn(isRail) {
  var btn = document.getElementById("sidebarRailBtn");
  if (!btn) return;
  var key = isRail ? "chrome.expandSidebar" : "chrome.collapseSidebar";
  var label = window.I18n ? I18n.t(key) : (isRail ? "Expand sidebar" : "Collapse sidebar");
  btn.setAttribute("aria-label", label);
  btn.setAttribute("title", label);
}
document.addEventListener("DOMContentLoaded", function () {
  _sidebarRailSyncBtn(document.documentElement.classList.contains("sidebar-rail"));
});

// i18n.js fires this on every language switch. I18n.apply(document) (called
// by I18n itself) already refreshes every static data-i18n[-*] attribute;
// this re-derives the handful of labels core.js builds dynamically in JS
// (theme/density/sidebar-rail titles carry live state, connection chip text
// isn't attribute-driven at all).
document.addEventListener("i18n:change", function () {
  var themeMode = "auto";
  try { themeMode = localStorage.getItem("themeOverride") || "auto"; } catch (e) {}
  _themeUpdateToggleIcon(themeMode);
  _densitySyncBtn(document.documentElement.getAttribute("data-density") || "comfortable");
  _sidebarRailSyncBtn(document.documentElement.classList.contains("sidebar-rail"));
  _connLabelSync();

  // Page bodies built as JS strings (rather than data-i18n markup) keep the
  // language they were rendered in, so they have to be redrawn.
  //
  // EXPLICITLY NOT pageInit(). Every settings sub-page's init re-reads the
  // device and re-fills the form — sdInit, netInit, thInit, dlInit, clLoad
  // and expLoad all call setVal/setChk down their whole field list — so
  // routing a language switch through pageInit silently reverts whatever the
  // reader had typed and not yet saved. Changing a label must not be able to
  // discard an edit. These entry points redraw a generated body and nothing
  // else; the form sub-pages need no entry here at all, because their markup
  // is data-i18n and I18n.apply() above has already done them.
  var RERENDER = {
    settings:  function () { if (typeof hubStatusInit === "function") hubStatusInit(); },
    sensors:   function () { if (typeof sensorsLoad === "function") sensorsLoad(); },
    files:     function () { if (typeof filesRender === "function") filesRender(); },
    dashboard: function () { if (typeof dbLoadCards === "function") dbLoadCards(); },
    // Re-renders from the rows already parsed, so it keeps the reader's
    // chosen log file — logsInit() would rebuild the picker and drop it.
    logs:      function () { if (typeof dbApplyFilters === "function" && dbFilteredData && dbFilteredData.length) dbApplyFilters(); },
    // live redraws itself from the next SSE tick (1 Hz), and nodes/kindle
    // subscribe to this event themselves so they can redraw from their
    // working copy without re-fetching over unsaved edits.
  };
  var redraw = RERENDER[currentPage];
  if (redraw) {
    try { redraw(); } catch (e) { console.warn("i18n re-render failed for", currentPage, e); }
  }
});

// WCAG 2.4.1 skip-to-content — programmatic focus instead of #anchor so
// we don't trigger the SPA hash router (gemini review PR #47).  Focuses
// whichever <main class="page active"> is currently visible.
function skipToContent() {
  var target = document.querySelector(".page.active") ||
               document.querySelector(".page");
  if (!target) return;
  if (target.getAttribute("tabindex") === null) {
    target.setAttribute("tabindex", "-1");
  }
  target.focus({ preventScroll: false });
}

// Initialise toggle icon on first script run (DOM is ready since we're at the
// bottom of <body>).
(function () {
  var pref = "auto";
  try { pref = localStorage.getItem("themeOverride") || "auto"; } catch (e) {}
  _themeUpdateToggleIcon(pref);
})();

// Pass 7 CSRF — returns a Promise<string> with the per-boot token.
// Caches the token in window.__csrfToken and deduplicates concurrent fetches
// by holding the in-flight Promise in _csrfFetch until it settles.
var _csrfFetch = null;
function getCsrfToken() {
  if (window.__csrfToken) return Promise.resolve(window.__csrfToken);
  if (_csrfFetch) return _csrfFetch;
  _csrfFetch = fetchWithTimeout("/api/csrf-token", { credentials: "same-origin" }, 15000)
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(function (d) {
      if (d && d.token) window.__csrfToken = d.token;
      return window.__csrfToken || "";
    })
    .catch(function () { return ""; })
    .finally(function () { _csrfFetch = null; });
  return _csrfFetch;
}
// Fetched on the first mutating request, not at load: a page load is when
// the device has least heap, and most loads never post anything.

// Mutating helper: appends ?csrf=<token> to url and retries once on 403.
// Usage: postWithCsrf(url, opts, timeoutMs).then(r => r.json())
function postWithCsrf(url, opts, timeoutMs) {
  opts = opts || {};
  opts.method = opts.method || "POST";
  return getCsrfToken().then(function (token) {
    var u = token ? url + (url.indexOf("?") >= 0 ? "&" : "?") + "csrf=" + encodeURIComponent(token) : url;
    return fetchWithTimeout(u, opts, timeoutMs || 15000).then(function (r) {
      if (r.status === 403) {
        window.__csrfToken = null;
        return getCsrfToken().then(function (t) {
          var u2 = t ? url + (url.indexOf("?") >= 0 ? "&" : "?") + "csrf=" + encodeURIComponent(t) : url;
          return fetchWithTimeout(u2, opts, timeoutMs || 15000);
        });
      }
      return r;
    });
  });
}
window.postWithCsrf = postWithCsrf;

// Pin checks and the board header live in www/js/pins.js (window.Pins),
// shared by the first-run wizard, Hardware, the sensor editor and the
// add-sensor wizard.


// ============================================================================
// NAVIGATION
// ============================================================================
function nav(el) {
  var page = el.getAttribute("data-page");
  location.hash = page;
  return false;
}

// Pages whose markup is shipped as a separate /pages/<name>.html file and
// injected on first navigation.  Keep dashboard/live/files/settings hub
// inlined in index.html for fast first paint.
var LAZY_PAGES = {
  settings_device:    1,
  settings_hardware:  1,
  settings_datalog:   1,
  settings_corelogic: 1,
  settings_export:    1,
  settings_theme:     1,
  settings_network:   1,
  settings_time:      1,
  settings_modules:   1,
  settings_platform:  1, // aggregator: hardware + core logic + modules
  settings_netime:    1, // aggregator: network + time
  settings_nodes:     1, // unified ESP-NOW + WiFi remote nodes (redesign 1a)
  settings_kindle:    1, // the e-ink dashboard's appearance
  update:             1,
};
var _loadedPartials = {};   // page name → true once injected
var _inflightPartials = {}; // page name → Promise in flight

// A string in the page's language, for the messages this file writes itself.
function coreT(key, vars) { return window.I18n ? I18n.t(key, vars) : key; }

function loadPagePartial(page) {
  if (!LAZY_PAGES[page]) return Promise.resolve();
  if (_loadedPartials[page]) return Promise.resolve();
  if (_inflightPartials[page]) return _inflightPartials[page];

  var url = "/pages/" + page + ".html";
  var p = fetchWithTimeout(url, {}, 15000)
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.text();
    })
    .then(function (html) {
      // Inject into <main id="main-content"> so the partial becomes a real
      // sibling of the inlined .page sections and lands inside the .app CSS
      // grid's "main" area. Appending to <body> puts it OUTSIDE the grid, so
      // it renders below the full-height app — i.e. below the sidebar.
      var host  = document.createElement("div");
      host.innerHTML = html;
      var mount = document.getElementById("main-content") || document.body;
      while (host.firstChild) mount.appendChild(host.firstChild);
      _loadedPartials[page] = true;
      // click/change/submit/input delegate from document already catch events
      // inside the new nodes; onerror does not bubble, so wire those directly.
      wireLateErrorHandlers(document);
      // icons.js only runs swap() once on DOMContentLoaded. Lazily-injected
      // page partials load afterwards, so their <span data-icon> placeholders
      // would otherwise never be replaced with SVGs (blank icons on Network,
      // Hardware, etc.). Swap the freshly-injected page element now.
      // A valid partial always contains its #page-<name> element, so scope
      // both the icon swap and the i18n pass to it — never fall back to
      // document.body (that would re-scan everything already in the SPA on
      // each navigation).
      var injected = document.getElementById("page-" + page);
      if (injected) {
        if (window.Icons && Icons.swap) Icons.swap(injected);
        if (window.I18n) I18n.apply(injected);
      }
    })
    .catch(function (e) {
      console.error("loadPagePartial(" + page + ") failed:", e);
      // Swallow — navigateTo's existing fallback will land the user on the
      // settings hub if the page element is still missing.
    })
    .then(function () {
      delete _inflightPartials[page];
    });

  _inflightPartials[page] = p;
  return p;
}

// Counts navigations, so that a page whose partial arrives late (a second link
// was clicked meanwhile) does not take the place of the one asked for last.
var _navSeq = 0;
function navigateTo(page) {
  var myNav = ++_navSeq;
  // Stop live timers when leaving live page
  if (currentPage === "live" && page !== "live") {
    if (liveTimer) {
      clearInterval(liveTimer);
      liveTimer = null;
    }
    if (liveES) {
      try { liveES.close(); } catch (e) {}
      liveES = null;
    }
    if (liveLogsTimer) {
      clearInterval(liveLogsTimer);
      liveLogsTimer = null;
    }
    // Its watchdog reopened the live channel 10 s later, on another page.
    if (typeof liveStopKeepalive === "function") liveStopKeepalive();
  }

  // Stop dashboard /api/latest polling when leaving the dashboard
  if (currentPage === "dashboard" && page !== "dashboard") {
    if (typeof dbStopPolling === "function") dbStopPolling();
  }

  loadPagePartial(page).then(function () {
    if (myNav !== _navSeq) return;
    if (LAZY_PAGES[page] && !document.getElementById("page-" + page)) {
      // The page did not arrive. The hub is shown in its place, under its own
      // address, so that the same link can be clicked again.
      showToast(coreT("common.pageNotLoaded"), coreT("common.noConnection"), "err");
      history.replaceState(null, "", "#settings");
      page = "settings";
    }
    document.querySelectorAll(".page").forEach(function (p) {
      p.classList.remove("active");
    });
    document.querySelectorAll(".nav-item, .bnav").forEach(function (a) {
      a.classList.remove("active");
    });

    var topPage = page.startsWith("settings") ? "settings" : page;
    currentPage = page;

    var pageEl = document.getElementById("page-" + page);
    if (pageEl) {
      pageEl.classList.add("active");
    } else {
      var hub = document.getElementById("page-settings");
      if (hub) hub.classList.add("active");
      topPage = "settings";
      currentPage = "settings";
    }

    document
      .querySelectorAll('[data-page="' + topPage + '"]')
      .forEach(function (a) {
        a.classList.add("active");
      });

    pageInit(page);
  });
}

function showSubpage(page) {
  location.hash = page;
}

function pageInit(page) {
  switch (page) {
    case "dashboard":
      dbInit();
      break;
    case "logs":
      logsInit();
      break;
    case "files":
      filesInit();
      break;
    case "live":
      liveInit();
      break;
    case "settings_device":
      sdInit();
      break;
    case "settings_hardware":
      hwInit();
      break;
    case "settings_theme":
      thInit();
      break;
    case "settings_network":
      netInit();
      break;
    case "settings_time":
      timeInit();
      break;
    case "settings_datalog":
      dlInit();
      break;
    case "update":
      otaInit();
      break;
    case "alerts":
      if (typeof alertsOpen === "function") alertsOpen();
      break;
    case "sensors":
      sensorsLoad();
      break;
    case "settings_corelogic":
      clLoad();
      break;
    case "settings_export":
      expLoad();
      break;
    case "settings_modules":
      modulesInit();
      break;
    case "settings_nodes":
      nodesInit();
      break;
    case "settings_kindle":
      kindleInit();
      break;
    case "settings":
      if (typeof hubStatusInit === "function") hubStatusInit();
      break;
  }
}

// ============================================================================
// HELPERS
// ============================================================================
// Toast notifications (Claude Design phase 3).
//
// Backward-compatible with the legacy two-arg form:
//     showToast(msg, "success" | "error")
// plus the richer three-arg form from the design spec:
//     showToast(title, msg, "ok" | "warn" | "err" | "info")
// Aliases: "success" → "ok", "error" → "err".  Each toast carries a Lucide
// icon, an optional body message, a close button, and a countdown bar that
// drains across the 3 s lifetime.
function showToast(a, b, c) {
  var container = document.getElementById("toastContainer");
  if (!container) return;

  var title, msg, type;
  if (arguments.length >= 3) {
    title = a || ""; msg = b || ""; type = c || "info";
  } else {
    title = a || "";  msg = "";  type = b || "info";
  }

  // Normalise legacy type names.
  var typeMap = { success: "ok", error: "err" };
  type = typeMap[type] || type;
  // Distinct icons per type — `err` uses alert-triangle (not `x`) so it
  // doesn't visually collide with the toast's close button (gemini review
  // PR #47).  Mirrors the OTA popup's error icon for consistency.
  var ICON = { ok: "check", warn: "alert-triangle", err: "alert-triangle", info: "info" };
  var iconName = ICON[type] || "info";

  var el = document.createElement("div");
  el.className = "toast toast-" + type;
  el.setAttribute("role", type === "err" ? "alert" : "status");
  el.setAttribute("aria-live", type === "err" ? "assertive" : "polite");

  var iconSpan = document.createElement("span");
  iconSpan.className = "toast-icon";
  iconSpan.setAttribute("data-icon", iconName);
  el.appendChild(iconSpan);

  var body = document.createElement("div");
  body.className = "toast-body";
  var titleEl = document.createElement("div");
  titleEl.className = "toast-title";
  titleEl.textContent = title;
  body.appendChild(titleEl);
  if (msg) {
    var msgEl = document.createElement("div");
    msgEl.className = "toast-msg";
    msgEl.textContent = msg;
    body.appendChild(msgEl);
  }
  el.appendChild(body);

  var close = document.createElement("button");
  close.type = "button";
  close.className = "toast-close";
  close.setAttribute("aria-label", window.I18n ? I18n.t("chrome.toastDismiss") : "Dismiss notification");
  var closeIcon = document.createElement("span");
  closeIcon.setAttribute("data-icon", "x");
  close.appendChild(closeIcon);
  el.appendChild(close);

  var countdown = document.createElement("div");
  countdown.className = "toast-countdown";
  countdown.style.animationDuration = "3000ms";
  el.appendChild(countdown);

  container.appendChild(el);
  if (window.Icons && Icons.swap) Icons.swap(el);

  function dismiss() {
    if (!container.contains(el)) return;
    el.classList.add("toast-dismissing");
    setTimeout(function () {
      if (container.contains(el)) container.removeChild(el);
    }, 260);
  }
  close.addEventListener("click", dismiss);
  setTimeout(dismiss, 3000);
}

// showUndoToast(title, msg, onUndo, opts?)
// Wraps showToast with an "Undo" affordance for low-risk destructive
// actions (delete file, remove sensor, reset layout).  The action is taken
// optimistically — caller already removed the data — and onUndo() is
// called only if the user clicks Undo before the toast (8 s default) drains.
//   opts.duration  override the 8 000 ms default
//   opts.onCommit  fires on dismiss (timeout or close) when undo was NOT clicked
function showUndoToast(title, msg, onUndo, opts) {
  opts = opts || {};
  var duration = opts.duration || 8000;
  var container = document.getElementById("toastContainer");
  if (!container) return;

  var el = document.createElement("div");
  el.className = "toast toast-info toast-undo";
  el.setAttribute("role", "status");
  el.setAttribute("aria-live", "polite");

  var iconSpan = document.createElement("span");
  iconSpan.className = "toast-icon";
  iconSpan.setAttribute("data-icon", "info");
  el.appendChild(iconSpan);

  var body = document.createElement("div");
  body.className = "toast-body";
  var titleEl = document.createElement("div");
  titleEl.className = "toast-title";
  titleEl.textContent = title || "";
  body.appendChild(titleEl);
  if (msg) {
    var msgEl = document.createElement("div");
    msgEl.className = "toast-msg";
    msgEl.textContent = msg;
    body.appendChild(msgEl);
  }
  el.appendChild(body);

  var undoBtn = document.createElement("button");
  undoBtn.type = "button";
  undoBtn.className = "btn-mini toast-undo-btn";
  undoBtn.textContent = window.I18n ? I18n.t("chrome.toastUndo") : "Undo";
  el.appendChild(undoBtn);

  var close = document.createElement("button");
  close.type = "button";
  close.className = "toast-close";
  close.setAttribute("aria-label", window.I18n ? I18n.t("chrome.toastDismiss") : "Dismiss notification");
  var closeIcon = document.createElement("span");
  closeIcon.setAttribute("data-icon", "x");
  close.appendChild(closeIcon);
  el.appendChild(close);

  var countdown = document.createElement("div");
  countdown.className = "toast-countdown";
  countdown.style.animationDuration = duration + "ms";
  el.appendChild(countdown);

  container.appendChild(el);
  if (window.Icons && Icons.swap) Icons.swap(el);

  var dismissed = false;
  var undone   = false;
  var timer    = null;

  function dismiss(committed) {
    if (dismissed) return;
    dismissed = true;
    clearTimeout(timer);
    if (committed && !undone && typeof opts.onCommit === "function") {
      try { opts.onCommit(); } catch (e) {}
    }
    el.classList.add("toast-dismissing");
    setTimeout(function () {
      if (container.contains(el)) container.removeChild(el);
    }, 260);
  }

  undoBtn.addEventListener("click", function () {
    undone = true;
    if (typeof onUndo === "function") {
      try { onUndo(); } catch (e) {}
    }
    dismiss(false);
  });
  close.addEventListener("click", function () { dismiss(true); });
  timer = setTimeout(function () { dismiss(true); }, duration);
}
window.showUndoToast = showUndoToast;

// emptyState(opts) — returns DOM for the design's structured empty state.
// opts: { icon, title, msg, ctaText, ctaPage }.  Title is required;
// everything else is optional.  Used by page renderers to swap raw
// "Loading..." / "No X" strings for an icon + message + optional CTA.
//
//   container.innerHTML = "";
//   container.appendChild(emptyState({
//     icon: "folder", title: "No files",
//     msg: "Upload a file to get started.",
//     ctaText: "Upload", ctaPage: "files",
//   }));
function emptyState(opts) {
  opts = opts || {};
  var wrap = document.createElement("div");
  wrap.className = "empty-state";

  if (opts.icon) {
    var ic = document.createElement("span");
    ic.className = "empty-icon";
    var iSpan = document.createElement("span");
    iSpan.setAttribute("data-icon", opts.icon);
    ic.appendChild(iSpan);
    wrap.appendChild(ic);
  }
  if (opts.title) {
    var t = document.createElement("div");
    t.className = "empty-title";
    t.textContent = opts.title;
    wrap.appendChild(t);
  }
  if (opts.msg) {
    var m = document.createElement("div");
    m.className = "empty-msg";
    m.textContent = opts.msg;
    wrap.appendChild(m);
  }
  if (opts.ctaText && opts.ctaPage) {
    var btn = document.createElement("button");
    btn.type = "button";
    btn.className = "btn primary empty-cta";
    btn.setAttribute("data-click", "navPage");
    btn.setAttribute("data-page", opts.ctaPage);
    btn.textContent = opts.ctaText;
    wrap.appendChild(btn);
  }

  // If Icons module is loaded, swap the data-icon spans now.
  if (window.Icons && Icons.swap) Icons.swap(wrap);
  return wrap;
}

// A short age from seconds: "42s", "3m", "2h", "1d" (in Bulgarian "42 с",
// "3 мин", "2 ч", "1 д"). Shared by the Sensors and Nodes pages.
function fmtShortAge(sec) {
  var t = function (k, n) { return window.I18n ? I18n.t("common." + k, { n: n }) : n + k.charAt(3).toLowerCase(); };
  var s = Math.round(sec);
  if (s < 60) return t("ageS", s);
  var m = Math.round(s / 60);
  if (m < 60) return t("ageM", m);
  var h = Math.round(m / 60);
  if (h < 24) return t("ageH", h);
  return t("ageD", Math.round(h / 24));
}

// HTML-escape for safe insertion into innerHTML. Use textContent / DOM
// construction where possible; reach for esc() only when string templates
// are unavoidable. Defined in core.js so all later modules can call it.
function esc(s) {
  if (s === undefined || s === null) return "";
  return String(s)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

function setEl(id, val) {
  var e = document.getElementById(id);
  if (e && val !== undefined && val !== null) e.textContent = val;
}
function setElStyle(id, prop, val) {
  var e = document.getElementById(id);
  if (e && val) e.style[prop] = val;
}
function setVal(id, val) {
  var e = document.getElementById(id);
  if (e && val !== undefined && val !== null) e.value = val;
}
function setChk(id, val) {
  var e = document.getElementById(id);
  if (e) e.checked = !!val;
}
function getVal(id) {
  var e = document.getElementById(id);
  return e ? e.value : "";
}

function fmtBytes(b) {
  if (!b && b !== 0) return "-";
  if (b >= 1073741824) return (b / 1073741824).toFixed(2) + " GB";
  if (b >= 1048576) return (b / 1048576).toFixed(1) + " MB";
  if (b >= 1024) return (b / 1024).toFixed(1) + " KB";
  return b + " B";
}

function hexToRgba(hex, a) {
  if (!hex || hex.length < 7) return "rgba(149,165,166," + a + ")";
  var r = parseInt(hex.slice(1, 3), 16),
    g = parseInt(hex.slice(3, 5), 16),
    b = parseInt(hex.slice(5, 7), 16);
  return "rgba(" + r + "," + g + "," + b + "," + a + ")";
}

function togglePass(id) {
  var e = document.getElementById(id);
  if (e) e.type = e.type === "password" ? "text" : "password";
}

function showMsg(containerId, html, autoClear) {
  var el = document.getElementById(containerId);
  if (el) {
    el.innerHTML = html;
    // One timer per slot: the previous message's timer used to fire on the
    // NEXT message, wiping it after a fraction of its 4 s when two arrived
    // close together (a node update started just after a save, say).
    if (el._msgTimer) { clearTimeout(el._msgTimer); el._msgTimer = null; }
    if (autoClear)
      el._msgTimer = setTimeout(function () {
        el._msgTimer = null;
        el.innerHTML = "";
      }, 4000);
  }
}

// ── Pages whose form shows what the device holds ───────────────────────────
// A form drawn from a read that failed shows defaults, and saving it writes
// those defaults over the real settings. So a control that saves carries
// data-needs="<what it was filled from>" and stays disabled until that read
// has succeeded; a failed one says so at the top of the page and offers to
// try again. `state` is "load", "ok" or "fail".
function pageNeeds(page, need, state, retry) {
  var root = document.getElementById("page-" + page);
  if (!root) return;
  root.querySelectorAll('[data-needs~="' + need + '"]').forEach(function (el) {
    el.disabled = state !== "ok";
  });
  var fails = root._loadFails || (root._loadFails = {});
  if (state === "fail") fails[need] = retry; else delete fails[need];
  // One notice however many reads failed: trying again repeats them all.
  var old = root.querySelector(".load-fail");
  if (old) old.remove();
  var need1 = Object.keys(fails)[0];
  if (!need1) return;
  var box = document.createElement("div");
  box.className = "alert alert-error load-fail";
  box.setAttribute("role", "alert");
  box.innerHTML = '<span data-i18n="common.loadFailedNoSave"></span> ' +
    '<button type="button" class="btn" data-i18n="common.tryAgain"></button>';
  box.querySelector("button").addEventListener("click", fails[need1]);
  var head = root.querySelector(".page-head");
  if (head) head.insertAdjacentElement("afterend", box);
  else root.insertBefore(box, root.firstChild);
  if (window.I18n) I18n.apply(box);
}

// Read /export_settings into CFG and fill `page` from it. `fill` may return a
// promise; the page's save buttons open only once it is done.
function loadSettings(page, retry, fill) {
  pageNeeds(page, "config", "load");
  return fetchWithTimeout("/export_settings", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(new Error("HTTP " + r.status)); })
    .then(function (d) {
      if (!d || d.ok === false) throw new Error((d && d.error) || "no settings");
      CFG = d;
      return fill(d);
    })
    .then(function () { pageNeeds(page, "config", "ok"); })
    .catch(function (e) {
      console.error("loadSettings(" + page + "):", e);
      pageNeeds(page, "config", "fail", retry);
    });
}

// A write's answer: the handlers report a refusal as {"ok":false} inside a
// 200, so the HTTP status alone says nothing. Resolves with the body.
function writeAnswer(r) {
  return r.text().then(function (txt) {
    var d = null;
    try { d = JSON.parse(txt); } catch (e) {}
    if (!r.ok || (d && d.ok === false)) throw new Error((d && d.error) || "HTTP " + r.status);
    return d || {};
  });
}

var PAGE_MSG_IDS = {
  settings_device: "sd-msg",
  settings_hardware: "hw-msg",
  settings_theme: "th-msg",
  settings_network: "net-msg",
  settings_time: "time-msg",
  settings_datalog: "dl-msg",
  sensors:          "sl-msg",
  settings_nodes:   "nd-msg",
  settings_kindle:  "kd-msg",
};

function settingsSave(ev, url, form, restart) {
  if (ev) ev.preventDefault();

  // Pending state: disable the submit button + swap its label for a spinner
  // while the ESP round-trip is in flight (guards against double-submits on
  // slow links). Restart-flagged saves keep the spinner — the device is
  // rebooting and the restart flow owns the rest of the UX.
  var submitBtn = form && form.querySelector('button[type="submit"]');
  function setPending(on) {
    if (!submitBtn) return;
    submitBtn.disabled = on;
    submitBtn.classList.toggle("btn-loading", on);
  }
  function msgIdForPage() {
    return PAGE_MSG_IDS[currentPage] ||
      currentPage.replace("settings_", "") + "-msg";
  }

  var bootBefore = ST && ST.boot;
  function doPost(token, isRetry) {
    var fd = new FormData(form);
    if (token) fd.append("csrf", token);
    var xhr = new XMLHttpRequest();
    xhr.open("POST", url);
    xhr.onload = function () {
      // 403 csrf mismatch — clear cache and retry once with a fresh token.
      // Checked before the restart bail-out so restart-tagged forms get the
      // retry too instead of dying silently on a stale token.
      if (xhr.status === 403 && !isRetry) {
        window.__csrfToken = null;
        getCsrfToken().then(function (t) { doPost(t, true); });
        return;
      }
      if (restart) {
        // On success the device reboots and the restart flow owns the UX —
        // keep the button pending. But a validation rejection (e.g. 400 for
        // a duplicate pin from /save_hardware) means no reboot is coming:
        // surface the error and re-enable the form.
        var rr = null;
        try { rr = JSON.parse(xhr.responseText); } catch (e) {}
        if (xhr.status >= 400 || (rr && rr.ok === false)) {
          setPending(false);
          showMsg(
            msgIdForPage(),
            "<div class='alert alert-error'>" +
              esc((rr && rr.error) || coreT("common.saveRejected", { s: xhr.status })) +
              "</div>",
            true,
          );
        } else {
          restartWait(bootBefore, currentPage === "settings_network");
        }
        return;
      }
      setPending(false);
      try {
        var r = JSON.parse(xhr.responseText);
        if (r.ok) {
          // No full-page reload: the form already shows what was saved.
          // Confirm via toast, then re-sync the shared caches (CFG +
          // /api/status) and app chrome that other pages read from.
          showToast(coreT("common.settingsSaved"), "ok");
          fetchWithTimeout("/export_settings")
            .then(function (res) { return res.ok ? res.json() : Promise.reject(res.status); })
            .then(function (cfg) { CFG = cfg; })
            .catch(function () {});
          getStatus({ maxAgeMs: 0 })
            .then(function (d) { applyStatus(d); })
            .catch(function () {});
        } else {
          showMsg(
            msgIdForPage(),
            "<div class='alert alert-error'>" +
              esc(r.error || coreT("common.saveRejected", { s: xhr.status })) + "</div>",
            true,
          );
        }
      } catch (e) {
        showMsg(
          msgIdForPage(),
          "<div class='alert alert-error'>" + esc(coreT("common.badReply")) + "</div>",
          true,
        );
      }
    };
    xhr.onerror = function () {
      setPending(false);
      showMsg(
        msgIdForPage(),
        "<div class='alert alert-error'>" + esc(coreT("common.saveNetError")) + "</div>",
        true,
      );
    };
    xhr.send(fd);
  }

  setPending(true);
  getCsrfToken().then(function (token) { doPost(token, false); });
}

// ============================================================================
// COMPONENT HELPERS  (Pass 4 A3)
// ============================================================================
// Tiny DOM builder: h("input", { type: "number", name: "x" })
// Children may be a string, a Node, or an array of those (nested allowed).
function h(tag, attrs, children) {
  var el = document.createElement(tag);
  if (attrs) {
    for (var k in attrs) {
      if (!Object.prototype.hasOwnProperty.call(attrs, k)) continue;
      var v = attrs[k];
      if (v === null || v === undefined || v === false) continue;
      if (k === "class")        el.className = v;
      else if (k === "style")   for (var sk in v) el.style[sk] = v[sk];
      else if (k === "html")    el.innerHTML = v;       // caller is responsible
      else if (k === "text")    el.textContent = v;     // safe
      else if (k.indexOf("on") === 0 && typeof v === "function")
                                el.addEventListener(k.substring(2), v);
      else if (k === "dataset") for (var dk in v) el.dataset[dk] = v[dk];
      else                      el.setAttribute(k, v === true ? "" : v);
    }
  }
  function add(c) {
    if (c == null || c === false) return;
    if (Array.isArray(c)) c.forEach(add);
    else el.appendChild(c.nodeType ? c : document.createTextNode(String(c)));
  }
  add(children);
  return el;
}

// ----------------------------------------------------------------------------
// Form.bind(host, schema, data) — schema-driven settings form renderer.
//
// schema = {
//   saveUrl:   "/save_hardware",       // POST target
//   restart:   true,                   // show restart popup on success
//   confirm:   "Save and restart?",    // optional pre-submit confirm()
//   submitLabel: "💾 Save & Restart",
//   sections: [
//     { title: "💾 Storage", hint: "...optional intro paragraph...",
//       fields: [
//         { name: "storageType", label: "Type", type: "select",
//           options: [["0","LittleFS"],["1","SD"]],
//           hint: "..." },
//         { row: [                                  // horizontal group
//           { name: "pinSdCS",   label: "CS",   type: "number",
//             showWhen: { storageType: "1" } },    // value-conditional
//           { name: "pinSdMOSI", label: "MOSI", type: "number" },
//         ]},
//         { name: "testMode", label: "Enable", type: "checkbox" },
//       ]
//     }
//   ]
// };
//
// Field types: text | number | password | select | checkbox | pin
// Per-field options: min, max, step, placeholder, hint, hidden, showWhen.
// Per-section: title, hint, fields, hidden.
//
// Form.bind returns the rendered <form>; values can be re-applied later via
// Form.fill(form, data). Submit is wired to settingsSave().
// ----------------------------------------------------------------------------
var Form = (function () {
  function field(f, data) {
    if (f.row) {
      return h("div", { class: "form-grid" }, f.row.map(function (sub) {
        return field(sub, data);
      }));
    }

    var val = (data != null && f.name in data) ? data[f.name] : f.value;
    var input;

    // A pin (www/js/pins.js): a text box that takes the board's label or a
    // GPIO, plus a hidden input carrying the GPIO under f.name, so the form
    // POST is unchanged. f.pinCtx is the board context; Pins.wire() makes
    // the hint line under it live.
    if (f.type === "pin" && window.Pins) {
      var box = document.createElement("div");
      box.innerHTML = Pins.field(f.name, f.label, typeof val === "number" ? val : parseInt(val, 10),
                                 f.pinCtx || null, { target: f.name });
      var pg = box.firstChild;
      if (f.showWhen) pg.setAttribute("data-showwhen", JSON.stringify(f.showWhen));
      if (f.hidden) pg.style.display = "none";
      return pg;
    }

    if (f.type === "select") {
      input = h("select", {
        name: f.name, id: f.id || null,
        class: "input",
      }, (f.options || []).map(function (opt) {
        var ov = Array.isArray(opt) ? opt[0] : opt.value;
        var ol = Array.isArray(opt) ? opt[1] : opt.label;
        var o = h("option", { value: ov, text: ol });
        if (String(val) === String(ov)) o.selected = true;
        return o;
      }));
    } else if (f.type === "checkbox") {
      input = h("input", {
        type: "checkbox", name: f.name, id: f.id || null, value: "1",
      });
      if (val) input.checked = true;
    } else {
      input = h("input", {
        type: f.type || "text", name: f.name, id: f.id || null,
        class: "input",
        min: f.min, max: f.max, step: f.step,
        placeholder: f.placeholder,
      });
      if (val !== undefined && val !== null) input.value = val;
    }

    var label = f.label
      ? h("label", { class: "field-label" },
          f.type === "checkbox" ? [input, " " + f.label] : f.label)
      : null;
    var hint = f.hint ? h("p", { class: "hint", text: f.hint }) : null;

    var group = h("div", {
      class: "field",
      dataset: f.showWhen ? { showwhen: JSON.stringify(f.showWhen) } : null,
    }, f.type === "checkbox" ? [label, hint] : [label, input, hint]);

    if (f.hidden) group.style.display = "none";
    return group;
  }

  function applyShowWhen(form) {
    var groups = form.querySelectorAll("[data-showwhen]");
    if (!groups.length) return;
    function eval1(spec) {
      for (var k in spec) {
        var el = form.elements[k];
        if (!el) return false;
        var v = el.type === "checkbox" ? (el.checked ? "1" : "") : el.value;
        if (String(v) !== String(spec[k])) return false;
      }
      return true;
    }
    function refresh() {
      groups.forEach(function (g) {
        var spec;
        try { spec = JSON.parse(g.dataset.showwhen); } catch (e) { return; }
        g.style.display = eval1(spec) ? "" : "none";
      });
    }
    form.addEventListener("change", refresh);
    refresh();
  }

  function bind(host, schema, data) {
    if (typeof host === "string") host = document.getElementById(host);
    if (!host) return null;
    host.innerHTML = "";

    var msgId = PAGE_MSG_IDS[currentPage] || (currentPage.replace("settings_","") + "-msg");
    var form = h("form", {}, [
      h("div", { id: msgId }),
      schema.sections.map(function (sec) {
        // A hidden section is still rendered, so its fields post the values
        // they hold and a save does not reset them.
        var card = h("div", { class: "card" }, [
          sec.title
            ? h("div", { class: "card-head", text: sec.title })
            : null,
          h("div", { class: "card-body" }, [
            sec.hint ? h("p", { class: "hint", text: sec.hint }) : null,
            sec.fields.map(function (f) { return field(f, data); }),
          ]),
        ]);
        if (sec.hidden) card.style.display = "none";
        return card;
      }),
      h("button", {
        type: "submit", class: "btn primary",
        text: schema.submitLabel || "💾 Save",
      }),
    ]);

    form.addEventListener("submit", function (ev) {
      if (schema.confirm && !confirm(schema.confirm)) {
        ev.preventDefault();
        return;
      }
      settingsSave(ev, schema.saveUrl, form, !!schema.restart);
    });

    host.appendChild(form);
    applyShowWhen(form);
    return form;
  }

  // Re-apply data values (e.g. after a refresh fetch).
  function fill(form, data) {
    if (!form || !data) return;
    Array.prototype.forEach.call(form.elements, function (el) {
      if (!el.name || !(el.name in data)) return;
      if (el.type === "checkbox") el.checked = !!data[el.name];
      else el.value = data[el.name];
    });
    form.dispatchEvent(new Event("change"));
  }

  return { bind: bind, fill: fill };
})();

// ============================================================================
// RESTART POPUP
// ============================================================================
function confirmRestart() { restartDevice("/restart"); }

// Restart through `url`, then wait for the device to answer again.
function restartDevice(url) {
  var before = ST && ST.boot;
  restartWait(before);
  postWithCsrf(url, { method: "POST" }, 10000)
    .then(function (r) {
      if (r.ok) return;
      restartWaitStop();
      hidePopup("restartPopup");
      showToast(coreT("chrome.restartRefused"), "HTTP " + r.status, "err");
    })
    .catch(function () { /* the device went down before it answered: expected */ });
}

// The popup while the device is away. It asks /api/status until a new boot
// answers and then loads the page again; the old one counted five seconds and
// reloaded, which on a device that takes longer opened a dead page.
// `before` is the boot count from before the restart, `net` true when the
// network settings were what changed, so that the address may have too.
var _rWait = 0, _rWaiting = false;
function restartWaitStop() { _rWait++; _rWaiting = false; }
// The dialog back to its question: a refused restart, or one the device never
// came back from, leaves it on the progress view.
function restartAsk() {
  document.getElementById("rPopButtons").style.display = "flex";
  document.getElementById("rPopProgress").style.display = "none";
  var again = document.getElementById("rPopAgain");
  if (again) again.remove();
  var icon = document.getElementById("rPopIcon");
  if (icon && window.Icons) icon.innerHTML = Icons.svg("refresh-cw");
  setEl("rPopTitle", coreT("chrome.restartTitle"));
  setEl("rPopMsg", coreT("chrome.restartMsg"));
}
function restartWait(before, net) {
  var me = ++_rWait, t0 = Date.now(), wentDown = false;
  var pop = document.getElementById("restartPopup");
  if (!pop) return;
  _rWaiting = true;
  restartAsk();
  pop.style.display = "flex";
  document.getElementById("rPopButtons").style.display = "none";
  document.getElementById("rPopProgress").style.display = "block";
  var icon = document.getElementById("rPopIcon");
  if (icon && window.Icons) icon.innerHTML = Icons.svg("clock");
  var msg = document.getElementById("rPopMsg"), bar = document.getElementById("rPopBar");
  setEl("rPopTitle", coreT("chrome.restarting"));
  setEl("rPopMsg", coreT(net ? "chrome.restartWaitNet" : "chrome.restartWait"));
  if (bar) bar.style.width = "3%";

  function poll() {
    if (me !== _rWait) return;
    var sec = (Date.now() - t0) / 1000;
    if (bar) bar.style.width = Math.min(95, sec / RESTART_WAIT_S * 100) + "%";
    fetchWithTimeout("/api/status", { cache: "no-store" }, 4000)
      .then(function (r) { return r.ok ? r.json() : null; })
      .catch(function () { wentDown = true; return null; })
      .then(function (d) {
        if (me !== _rWait) return;
        sec = (Date.now() - t0) / 1000;
        // A new boot count is the proof. Without one: it was gone and is
        // back, or it has answered all along well past any restart delay.
        if (d && ((before !== undefined && d.boot !== undefined && d.boot !== before) || wentDown || sec > 25)) {
          if (bar) bar.style.width = "100%";
          location.reload();
          return;
        }
        if (sec < RESTART_WAIT_S) { setTimeout(poll, 1500); return; }
        _rWaiting = false;
        setEl("rPopTitle", coreT("chrome.restartNoAnswer"));
        msg.textContent = coreT(net ? "chrome.restartGoneNet" : "chrome.restartGone");
        document.getElementById("rPopProgress").style.display = "none";
        var again = document.createElement("button");
        again.type = "button";
        again.id = "rPopAgain";
        again.className = "btn primary";
        again.textContent = coreT("common.tryAgain");
        again.addEventListener("click", function () { again.remove(); restartWait(before, net); });
        msg.insertAdjacentElement("afterend", again);
        again.focus();
      });
  }
  setTimeout(poll, 2500);
}
var RESTART_WAIT_S = 60;

// Enrol every handler referenced from markup via data-click / data-change /
// data-input / data-submit / data-error / data-backdrop-fn.  Anything not in
// this list is un-callable through the dispatcher even if injected HTML tries.
registerHandlers({
  navPage: navPage,
  quickThemeToggle: quickThemeToggle,
  quickDensityToggle: quickDensityToggle,
  accentPickerToggle: accentPickerToggle,
  setAccent: setAccent,
  sidebarRailToggle: sidebarRailToggle,
  skipToContent: skipToContent,
  showPopup: showPopup,
  hidePopup: hidePopup,
  showSubpage: showSubpage,
  backdropClose: backdropClose,
  hideParent: hideParent,
  togglePass: togglePass,
  settingsSaveForm: settingsSaveForm,
  submitParentForm: submitParentForm,
  confirmRestart: confirmRestart,
});

// ============================================================================
// KEYBOARD SHORTCUTS (Claude Design phase 5a)
//
// Two-key "G <letter>" sequences for top-level page nav; `?` opens a tiny
// help sheet listing every binding.  Skipped when focus is in a text input,
// so typing "go" in an SSID field doesn't hijack the keystroke.
// ============================================================================
(function () {
  "use strict";

  var MAP = {
    d: "dashboard",
    l: "live",
    s: "settings",
    f: "files",
    c: "sensors",   /* "core logic" in the design == sensors in current UI */
    u: "update"
  };

  var waitingForSecond = false;
  var timer = null;

  function inTypableContext(ev) {
    var t = ev.target;
    if (!t) return false;
    var tag = (t.tagName || "").toLowerCase();
    if (tag === "input" || tag === "textarea" || tag === "select") return true;
    if (t.isContentEditable) return true;
    return false;
  }

  // Locally scoped to the shortcut IIFE — named differently from the
  // global navigateTo(url) to avoid shadowing (gemini review PR #47).
  function triggerPageLink(pageId) {
    var link = document.querySelector('a[data-page="' + pageId + '"]');
    if (link) link.click();
  }

  function openHelp() {
    if (document.getElementById("kbHelpSheet")) return;
    var tt = window.I18n ? I18n.t : function (k) { return k; };
    var sheet = document.createElement("div");
    sheet.id = "kbHelpSheet";
    sheet.setAttribute("role", "dialog");
    sheet.setAttribute("aria-label", tt("chrome.kbTitle"));
    sheet.className = "kb-help-sheet";
    sheet.innerHTML =
      '<div class="kb-help-card">' +
        '<div class="kb-help-title">' + esc(tt("chrome.kbTitle")) + '</div>' +
        '<ul class="kb-help-list">' +
          '<li><kbd>⌘</kbd> <kbd>K</kbd><span>' + esc(tt("chrome.kbPalette", { ctrlK: "Ctrl K", slash: "/" })) + '</span></li>' +
          '<li><kbd>,</kbd><span>' + esc(tt("chrome.kbQuickSettings")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>D</kbd><span>' + esc(tt("chrome.kbDashboard")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>O</kbd><span>' + esc(tt("chrome.kbOverview")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>A</kbd><span>' + esc(tt("chrome.kbAlerts")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>L</kbd><span>' + esc(tt("chrome.kbLive")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>F</kbd><span>' + esc(tt("chrome.kbFiles")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>C</kbd><span>' + esc(tt("chrome.kbSensors")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>S</kbd><span>' + esc(tt("chrome.kbSettings")) + '</span></li>' +
          '<li><kbd>G</kbd> <kbd>U</kbd><span>' + esc(tt("chrome.kbUpdate")) + '</span></li>' +
          '<li><kbd>?</kbd><span>' + esc(tt("chrome.kbHelp")) + '</span></li>' +
          '<li><kbd>Esc</kbd><span>' + esc(tt("chrome.kbClose")) + '</span></li>' +
        '</ul>' +
        '<div class="kb-help-hint">' + esc(tt("chrome.kbHint")) + '</div>' +
      '</div>';
    sheet.addEventListener("click", function (ev) {
      if (clickedBackdrop(ev, sheet)) closeHelp();
    });
    document.body.appendChild(sheet);
  }
  function closeHelp() {
    var s = document.getElementById("kbHelpSheet");
    if (s && s.parentNode) s.parentNode.removeChild(s);
  }

  document.addEventListener("keydown", function (ev) {
    if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
    if (inTypableContext(ev)) return;

    var key = (ev.key || "").toLowerCase();

    if (key === "escape") {
      closeHelp();
      return;
    }
    if (ev.key === "?") {
      ev.preventDefault();
      openHelp();
      return;
    }

    if (waitingForSecond) {
      waitingForSecond = false;
      clearTimeout(timer);
      if (MAP[key]) {
        ev.preventDefault();
        triggerPageLink(MAP[key]);
      }
      return;
    }

    if (key === "g") {
      ev.preventDefault();
      waitingForSecond = true;
      timer = setTimeout(function () { waitingForSecond = false; }, 1200);
    }
  });
})();

