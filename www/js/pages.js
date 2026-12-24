/**
 * /www/js/pages.js — dashboard, files, live pages
 * Loaded after core.js. Depends on globals: ST, CFG, currentPage,
 * setEl/setVal/getVal/showToast/showMsg, navigateTo, fmtBytes.
 */
"use strict";

// Same guarded-lookup idiom as ndT() in nodes.js: i18n.js loads before this
// file, so window.I18n is normally present, but the guard keeps pages.js
// safe if it's ever loaded standalone.
function pgT(key, vars) { return window.I18n ? I18n.t(key, vars) : key; }

// ============================================================================
// ══ PAGE: DASHBOARD ══
// uPlot replaces Chart.js as the sole chart engine.  uPlot is canvas-based,
// ~50 KB gzipped, and renders the time-series workloads we need much faster
// than Chart.js.  serveStatic auto-serves a `.gz` sibling so a single
// uPlot.iife.min.js.gz on LittleFS is enough.
// ============================================================================
var _uPlotLoading = false;
var _uPlotLoaded  = false;
var _uPlotCbs     = [];

function dbLoadUPlot(cb) {
  if (_uPlotLoaded || typeof uPlot !== "undefined") {
    _uPlotLoaded = true;
    cb();
    return;
  }
  _uPlotCbs.push(cb);
  if (_uPlotLoading) return;
  _uPlotLoading = true;

  var th = ST.theme || CFG.theme || {};
  var preferLocal = th.chartSource === 0 || th.chartSource === "0";

  function _safeChartPath(s) {
    if (!s || typeof s !== "string") return null;
    if (s.length > 128) return null;
    if (s.indexOf('"') >= 0 || s.indexOf("'") >= 0 ||
        s.indexOf('<') >= 0 || s.indexOf('>') >= 0 ||
        s.indexOf('\n') >= 0 || s.indexOf('\r') >= 0) return null;
    if (s.startsWith('//') || (!s.startsWith('/') && !s.startsWith('http'))) return null;
    return s;
  }
  var CDN_VERSION = "1.6.32";
  var CDN_JS_SRI  = "sha384-Gx3t0zdBAuQOuvvmaLZj7HKEiSgWTAs+VdtNY7wt19QDPTDQjFIwAuXDj0zeN00c";
  var CDN_CSS_SRI = "sha384-IfV0B7MIOYuO95kO9G5ySKPz/85zqFNOAs8iy4tkK5zd9izhJAB8b7lHrwYqqmYE";
  var localSrc = _safeChartPath(th.chartLocalPath) || "/uPlot.iife.min.js";
  var cdnSrc   = "https://cdn.jsdelivr.net/npm/uplot@" + CDN_VERSION + "/dist/uPlot.iife.min.js";
  var localCss = "/uPlot.min.css";
  var cdnCss   = "https://cdn.jsdelivr.net/npm/uplot@" + CDN_VERSION + "/dist/uPlot.min.css";

  function fire() {
    _uPlotLoaded = true;
    _uPlotLoading = false;
    _uPlotCbs.forEach(function (fn) { fn(); });
    _uPlotCbs = [];
  }

  function _giveUp() {
    _uPlotLoading = false;
    var err = document.getElementById("errorMsg");
    if (err) {
      err.innerHTML = pgT("dashboard.chartsUnavailableHtml");
      err.style.display = "block";
    }
    if (typeof showToast === "function") {
      showToast(pgT("dashboard.uplotLoadFailed"), "error");
    }
  }

  // Stylesheet: best-effort — uPlot renders without its CSS (just loses some
  // grid styling). CDN mode falls back to the local copy; Local mode never
  // reaches out to the internet.
  var link = document.createElement("link");
  link.rel  = "stylesheet";
  link.href = preferLocal ? localCss : cdnCss;
  if (!preferLocal) {
    link.integrity   = CDN_CSS_SRI;
    link.crossOrigin = "anonymous";
  }
  link.onerror = function () {
    if (preferLocal) return;
    var link2 = document.createElement("link");
    link2.rel  = "stylesheet";
    link2.href = localCss;
    document.head.appendChild(link2);
  };
  document.head.appendChild(link);

  // Script: always try the local copy first (faster, works in captive-portal
  // AP mode). The jsdelivr CDN is used only when the user explicitly selected
  // "CDN" in Theme → Chart source — a missing local file no longer triggers a
  // silent external request against the Local (default) preference.
  var s = document.createElement("script");
  s.src = localSrc;
  s.onload = fire;
  s.onerror = function () {
    if (preferLocal) {
      _giveUp();
      return;
    }
    var s2 = document.createElement("script");
    s2.src         = cdnSrc;
    s2.integrity   = CDN_JS_SRI;
    s2.crossOrigin = "anonymous";
    s2.onload      = fire;
    s2.onerror     = _giveUp;
    document.head.appendChild(s2);
  };
  document.head.appendChild(s);
}

// ============================================================================
// SMART DASHBOARD — sensor cards with uPlot sparklines + /api/latest polling.
// State is held in module-scope vars so dbStopPolling() (called from core.js
// on navigation away) can reach the timer/charts without a global hop.
// ============================================================================
var dbCardCharts = {};   // key = `${id}::${metric}` → uPlot instance
var dbPollTimer  = null;
var dbRangeSec   = 3600; // default 1h, persisted in localStorage
var DB_POLL_MS   = 60000;

function dbStorageKey() { return "dashboard.v1"; }

function dbLoadPrefs() {
  try {
    var s = localStorage.getItem(dbStorageKey());
    if (!s) return {};
    var p = JSON.parse(s) || {};
    if (typeof p.rangeSec === "number") dbRangeSec = p.rangeSec;
    return p;
  } catch (e) { return {}; }
}

function dbSavePrefs(patch) {
  var p = dbLoadPrefs();
  Object.keys(patch || {}).forEach(function (k) { p[k] = patch[k]; });
  try { localStorage.setItem(dbStorageKey(), JSON.stringify(p)); } catch (e) {}
}

function dbCardKey(id, metric) { return id + "::" + metric; }

function dbInit() {
  var prefs = dbLoadPrefs();
  var rangeEl = document.getElementById("db-range");
  if (rangeEl) {
    if (prefs.rangeSec) rangeEl.value = String(prefs.rangeSec);
    dbRangeSec = parseInt(rangeEl.value, 10) || 3600;
  }
  dbLoadUPlot(function () { dbLoadCards(); });
}

function dbRangeChange(ev) {
  var v = parseInt(ev.target.value, 10);
  if (isNaN(v) || v <= 0) return;
  dbRangeSec = v;
  dbSavePrefs({ rangeSec: v });
  dbDestroyAllCharts();
  dbLoadCards();
}

function dbRefreshNow() {
  var status = document.getElementById("db-poll-status");
  if (status) { status.textContent = "🔄"; status.className = "text-primary"; }
  dbRefreshLatest();
}

function dbDestroyAllCharts() {
  Object.keys(dbCardCharts).forEach(function (k) {
    try { dbCardCharts[k].destroy(); } catch (e) {}
  });
  dbCardCharts = {};
}

function dbStartPolling() {
  if (dbPollTimer) return;
  dbPollTimer = setInterval(function () {
    // Page Visibility gate: skip the round-trip when the tab is hidden so
    // a backgrounded phone / minimised laptop doesn't keep waking the AP.
    if (document.hidden) return;
    dbRefreshLatest();
  }, DB_POLL_MS);
}

function dbStopPolling() {
  if (dbPollTimer) { clearInterval(dbPollTimer); dbPollTimer = null; }
  dbDestroyAllCharts();
}

// When the tab returns to foreground while the dashboard is active, do one
// immediate refresh instead of waiting up to DB_POLL_MS for the next tick.
document.addEventListener("visibilitychange", function () {
  if (document.hidden) return;
  if (currentPage === "dashboard" && dbPollTimer) dbRefreshLatest();
});

// Build the card grid from /api/sensors, then fetch a sparkline series
// (/api/data) per (sensor, metric) and seed each card chart.  Once cards
// are mounted, /api/latest polling drives the value labels in place.
function dbLoadCards() {
  var grid    = document.getElementById("db-cards");
  var loading = document.getElementById("db-loading");
  var empty   = document.getElementById("db-empty");
  if (!grid) return;
  if (empty)   empty.style.display   = "none";
  if (loading) loading.style.display = "";
  grid.style.display = "none";

  fetchWithTimeout("/api/sensors", {}, 15000)
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    })
    .then(function (d) {
      var sensors = (d && d.sensors) || [];
      // Each sensor exposes one or more metrics — we render one card per
      // (sensor, metric) pair so the user can see the full breakdown.
      var pairs = [];
      sensors.forEach(function (s) {
        if (s.status === "disabled") return;
        (s.metrics || []).forEach(function (m) {
          pairs.push({ id: s.id, type: s.type, name: s.name, metric: m });
        });
      });

      if (loading) loading.style.display = "none";
      if (!pairs.length) {
        if (empty) empty.style.display = "";
        return;
      }

      grid.innerHTML = pairs.map(dbBuildCardHtml).join("");
      grid.style.display = "";

      // Pull the spark series in parallel — chart creation is cheap so we
      // start polling /api/latest once they're all mounted.
      Promise.all(pairs.map(dbLoadSparkSeries))
        .then(function () {
          dbRefreshLatest();
          dbStartPolling();
        });
    })
    .catch(function (e) {
      if (loading) loading.style.display = "none";
      var err = document.getElementById("errorMsg");
      if (err) {
        err.textContent = pgT("dashboard.failedLoadSensors", { error: e });
        err.style.display = "block";
      }
    });
}

function dbBuildCardHtml(p) {
  var key = dbCardKey(p.id, p.metric);
  return ''
    + '<div class="sensor-card-mini" data-key="' + esc(key) + '">'
    +   '<div class="sensor-card-mini-header">'
    +     '<span class="sensor-card-mini-name" title="' + esc(p.id) + '">' + esc(p.name || p.id) + '</span>'
    +     '<span class="sensor-card-mini-metric">' + esc(p.metric) + '</span>'
    +   '</div>'
    +   '<div class="sensor-card-mini-value">'
    +     '<span class="value" data-card-value="' + esc(key) + '">--</span>'
    +     '<span class="unit" data-card-unit="' + esc(key) + '"></span>'
    +   '</div>'
    +   '<div class="sensor-card-mini-spark" data-card-spark="' + esc(key) + '"></div>'
    +   '<div class="sensor-card-mini-foot">'
    +     '<span class="ts" data-card-ts="' + esc(key) + '">—</span>'
    +     '<span class="quality" data-card-q="' + esc(key) + '"></span>'
    +   '</div>'
    + '</div>';
}

function dbLoadSparkSeries(p) {
  var key  = dbCardKey(p.id, p.metric);
  var now  = Math.floor(Date.now() / 1000);
  var from = now - dbRangeSec;
  // Pick a bucket that yields ~30 spark points across the chosen range.
  var bucket = "raw";
  if (dbRangeSec >= 86400)      bucket = "1h";
  else if (dbRangeSec >= 43200) bucket = "1h";
  else if (dbRangeSec >= 3600)  bucket = "5m";
  else if (dbRangeSec >= 900)   bucket = "1m";
  var url = "/api/data?sensor=" + encodeURIComponent(p.id)
          + "&metric=" + encodeURIComponent(p.metric)
          + "&from=" + from + "&to=" + now
          + "&agg=" + bucket + "&mode=lttb&limit=60";
  return fetchWithTimeout(url)
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(function (d) {
      var pts = (d && d.data) || [];
      var xs = pts.map(function (pt) { return pt.ts; });
      var ys = pts.map(function (pt) { return pt.v; });
      dbMountSparkChart(key, xs, ys);
    })
    .catch(function () { /* card stays without spark; foot shows '—' */ });
}

function dbMountSparkChart(key, xs, ys) {
  var host = document.querySelector('[data-card-spark="' + key + '"]');
  if (!host || typeof uPlot === "undefined") return;
  if (dbCardCharts[key]) {
    try { dbCardCharts[key].destroy(); } catch (e) {}
  }
  if (!xs.length) {
    host.innerHTML = '<span class="sensor-card-mini-empty">' + esc(pgT("dashboard.noData")) + '</span>';
    return;
  }
  host.innerHTML = "";
  var rootStyle = getComputedStyle(document.documentElement);
  var stroke = rootStyle.getPropertyValue("--accent").trim() || "#275673";
  dbCardCharts[key] = new uPlot({
    width:  host.clientWidth || 200,
    height: host.clientHeight || 48,
    pxAlign: false,
    cursor: { show: false },
    legend: { show: false },
    scales: { x: { time: true }, y: {} },
    axes:   [{ show: false }, { show: false }],
    series: [
      {},
      { stroke: stroke, width: 1.5, points: { show: false }, fill: stroke + "22" },
    ],
  }, [xs, ys], host);
  // Cards can be built while the page is display:none (host measures 0×0 and
  // the 200×48 fallback sticks, bleeding over the card footer once shown).
  // Re-sync to the real box on the next frame.
  requestAnimationFrame(function () {
    var u = dbCardCharts[key];
    var w = host.clientWidth, h = host.clientHeight;
    if (u && w && h && (u.width !== w || u.height !== h)) {
      try { u.setSize({ width: w, height: h }); } catch (e) {}
    }
  });
}

function dbRefreshLatest() {
  fetchWithTimeout("/api/latest")
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (d) {
      if (typeof setConnState === "function") setConnState(true);
      var status = document.getElementById("db-poll-status");
      if (status) {
        status.textContent = "✓ " + new Date().toLocaleTimeString();
        status.className = "badge ok";
      }
      var items = (d && d.items) || [];
      items.forEach(function (it) {
        var key = dbCardKey(it.id, it.metric);
        var v = document.querySelector('[data-card-value="' + key + '"]');
        var u = document.querySelector('[data-card-unit="' + key + '"]');
        var t = document.querySelector('[data-card-ts="' + key + '"]');
        var q = document.querySelector('[data-card-q="' + key + '"]');
        if (v) v.textContent = (it.value !== undefined && it.value !== null)
          ? Number(it.value).toPrecision(4) : "--";
        if (u) u.textContent = it.unit ? " " + it.unit : "";
        if (t) t.textContent = it.ts ? new Date(it.ts * 1000).toLocaleTimeString() : "—";
        if (q) {
          q.textContent =
            it.q === 1 ? "" :
            it.q === 2 ? pgT("dashboard.qualityEst") :
            it.q === 3 ? pgT("dashboard.qualityErr") : "?";
          q.className = "quality" + (it.q === 3 ? " text-danger" : "");
        }
      });
    })
    .catch(function () {
      if (typeof setConnState === "function") setConnState(false);
      var status = document.getElementById("db-poll-status");
      if (status) {
        status.textContent = pgT("dashboard.offline");
        status.className = "badge err";
      }
    });
}

// ============================================================================
// LEGACY LOG VIEWER (per-fill flowmeter pipe-delimited TXT, PLATFORM_LEGACY)
// Hosted on its own page (`#logs`); reuses the existing dbLoadData /
// dbApplyFilters / dbExportCSV / dbRenderChart pipeline below.
// ============================================================================
function logsInit() {
  dbLoadUPlot(function () {
    fetch("/api/filelist?filter=log&recursive=1&storage=" + encodeURIComponent(currentFilesStorage))
      .then(function (r) {
        // Throw on non-2xx so an error JSON body ({"ok":false,...}) lands in
        // .catch instead of falsely rendering "No log files found".
        if (!r.ok) throw new Error("HTTP " + r.status);
        return r.json();
      })
      .then(function (d) {
        var sel = document.getElementById("fileSelect");
        if (!sel) return;
        sel.innerHTML = "";
        var curFile = d.currentFile || ST.currentFile || "";
        if (!d.files || !d.files.length) {
          sel.innerHTML = "<option>" + esc(pgT("logs.noLogFiles")) + "</option>";
          return;
        }
        d.files.forEach(function (f) {
          var opt = document.createElement("option");
          opt.value = f.path;
          opt.textContent = f.path;
          if (curFile && f.path === curFile) opt.selected = true;
          sel.appendChild(opt);
        });
        dbLoadData();
      })
      .catch(function (e) {
        var err = document.getElementById("logsErrorMsg");
        if (err) {
          err.textContent = pgT("logs.errorLoadingFileList", { error: e.message });
          err.style.display = "block";
        }
      });
  });
}

// Matches original: function loadData()
function dbLoadData() {
  var file = getVal("fileSelect");
  if (!file || file === pgT("logs.noLogFiles")) return;
  var err = document.getElementById("logsErrorMsg");
  if (err) err.style.display = "none";
  // Pass storage explicitly so the load/download targets the same FS the list
  // came from (was relying on the server's currentStorageView).
  fetch("/download?file=" + encodeURIComponent(file) +
        "&storage=" + encodeURIComponent(currentFilesStorage))
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.text();
    })
    .then(function (data) {
      dbRawData = data;
      dbApplyFilters();
    })
    .catch(function (e) {
      if (err) {
        err.textContent = pgT("logs.errorLoading", { error: e.message });
        err.style.display = "block";
      }
    });
}

// Matches original: function applyFilters()
function dbApplyFilters() {
  // null = not read yet. An empty file is read ("" has no rows to show), and
  // asking for it again here never ended.
  if (dbRawData === null) {
    dbLoadData();
    return;
  }
  dbProcessData(dbRawData);
}

// Cancellation token for dbProcessData (PR #105 review, Codex P2): each
// call bumps the counter; in-flight chunked runs check their own captured
// version against this on every chunk and bail out if a newer call has
// started, so a user who edits the filter mid-parse can't end up with a
// stale callback overwriting dbFilteredData / chart state.
var _dbProcessVersion = 0;

// Matches original: function processData(data) — exact port of .ino embedded JS
function dbProcessData(data) {
  var myVersion = ++_dbProcessVersion;
  var lines = data.trim().split("\n");
  var filtered = [];
  var startVal = getVal("startDate");
  var endVal = getVal("endDate");
  var filterType = getVal("eventFilter");
  var pressType = getVal("pressFilter");
  var excZ =
    document.getElementById("excludeZero") &&
    document.getElementById("excludeZero").checked;
  var tVol = 0,
    tFF = 0,
    tPF = 0;

  var CHUNK_SIZE = 500;
  var idx = 0;

  function processChunk() {
    if (myVersion !== _dbProcessVersion) return; // superseded; bail silently
    var end = Math.min(idx + CHUNK_SIZE, lines.length);
    for (; idx < end; idx++) {
      var p = lines[idx].replace(/\r$/, "").split("|");
      if (p.length < 2) continue;
      // The header line (no digit in its first field) and the sensor rows
      // (trigger TIMER) share the file; this view is the water events.
      if (!/\d/.test(p[0])) continue;
      if (p.indexOf("TIMER") >= 0) continue;
      var dateStr = "",
        timeStr = "",
        endStr = "",
        boot = "",
        reason = "",
        vol = 0,
        ff = 0,
        pf = 0,
        i = 0;

      // Auto-detect date format (DD/MM/YYYY ┬╖ DD.MM.YYYY ┬╖ YYYY-MM-DD)
      if (
        p[0].match(/\d{2}[\/\.\-]\d{2}[\/\.\-]\d{4}/) ||
        p[0].match(/\d{4}\-\d{2}\-\d{2}/)
      ) {
        dateStr = p[0];
        i = 1;
      }
      if (p[i] && p[i].indexOf(":") >= 0) {
        timeStr = p[i];
        i++;
      }
      if (p[i] && (p[i].indexOf(":") >= 0 || p[i].match(/^\d+s$/))) {
        endStr = p[i];
        i++;
      }
      if (p[i] && p[i].indexOf("#:") === 0) {
        boot = p[i].substring(2);
        i++;
      }
      if (
        p[i] &&
        (p[i].indexOf("FF") >= 0 || p[i].indexOf("PF") >= 0 || p[i] === "IDLE" ||
         p[i] === "FLOW")
      ) {
        reason = p[i];
        i++;
      }
      if (p[i]) {
        var vs = p[i].replace("L:", "").replace(",", ".");
        vol = parseFloat(vs) || 0;
        i++;
      }
      if (p[i] && p[i].indexOf("FF") === 0) {
        ff = parseInt(p[i].replace("FF", "")) || 0;
        i++;
      }
      if (p[i] && p[i].indexOf("PF") === 0) {
        pf = parseInt(p[i].replace("PF", "")) || 0;
      }

      var entryDate = "";
      if (dateStr) {
        var m;
        if ((m = dateStr.match(/(\d{2})[\/\.](\d{2})[\/\.](\d{4})/)))
          entryDate = m[3] + "-" + m[2] + "-" + m[1];
        else if ((m = dateStr.match(/(\d{4})\-(\d{2})\-(\d{2})/)))
          entryDate = m[1] + "-" + m[2] + "-" + m[3];
      }

      // Filters — exact logic from original .ino
      if (startVal && entryDate && entryDate < startVal) continue;
      if (endVal && entryDate && entryDate > endVal) continue;
      if (
        filterType === "BTN" &&
        reason.indexOf("FF") < 0 &&
        reason.indexOf("PF") < 0
      )
        continue;
      if (filterType === "FF" && reason.indexOf("FF") < 0) continue;
      if (filterType === "PF" && reason.indexOf("PF") < 0) continue;
      if (pressType === "EXTRA" && ff === 0 && pf === 0) continue;
      if (pressType === "NONE" && (ff > 0 || pf > 0)) continue;
      if (excZ && vol === 0) continue;

      tFF += ff;
      tPF += pf;
      tVol += vol;
      var fullTime = timeStr + (endStr ? "-" + endStr : "");
      filtered.push({
        date: dateStr || "N/A",
        time: timeStr,
        fullTime: fullTime,
        boot: boot,
        vol: vol,
        reason: reason,
        ff: ff,
        pf: pf,
      });
    }

    if (idx < lines.length) {
      setTimeout(processChunk, 0);
    } else {
      // Final guard: another dbProcessData() call may have bumped the
      // version between the last chunk's check and this completion path.
      if (myVersion !== _dbProcessVersion) return;
      dbFilteredData = filtered;
      setEl("db-totalVol", tVol.toFixed(2) + " L");
      setEl("db-eventCount", filtered.length);
      setEl("db-totalFF", tFF);
      setEl("db-totalPF", tPF);
      dbRenderChart(filtered);
    }
  }

  processChunk();
}

// uPlot port of the legacy bar chart.  uPlot is a time-series engine, so
// each entry becomes a (x, volume) point with vertical bars drawn via the
// `paths` builder.  Per-bar coloring (FF / PF / other) is preserved via a
// custom paths function that emits one stroke per bar.
function dbRenderChart(data) {
  var ctx = document.getElementById("chart");
  if (!ctx) return;
  if (typeof uPlot === "undefined") {
    dbLoadUPlot(function () { dbRenderChart(data); });
    return;
  }
  if (dbChart) { dbChart.destroy(); dbChart = null; }

  var th = ST.theme || CFG.theme || {};
  var rootStyle = getComputedStyle(document.documentElement);
  var ffColor =
    th.ffColor || rootStyle.getPropertyValue("--ff-color").trim() || "#275673";

  var xs = data.map(function (_, i) { return i; });
  var ys = data.map(function (d) { return d.vol; });

  // uPlot custom paths: vertical bars from baseline to value, one color per bar.
  function barPaths(u, seriesIdx) {
    var data = u.data, idxs = data[0], vals = data[seriesIdx];
    var fill = new Path2D();
    var bw = Math.max(1, Math.floor((u.bbox.width / Math.max(1, idxs.length)) * 0.7));
    for (var i = 0; i < idxs.length; i++) {
      if (vals[i] == null) continue;
      var cx = u.valToPos(idxs[i], "x", true);
      var y0 = u.valToPos(0,       "y", true);
      var y1 = u.valToPos(vals[i], "y", true);
      fill.rect(cx - bw / 2, Math.min(y0, y1), bw, Math.abs(y1 - y0));
    }
    return { fill: fill, stroke: null };
  }

  var lblFmt = th.chartLabelFormat !== undefined ? th.chartLabelFormat : 0;
  function formatLabel(i) {
    var d = data[i] || {};
    if (lblFmt === 1) return d.boot ? "#" + d.boot : "#?";
    if (lblFmt === 2) return d.date + " " + d.time + (d.boot ? " #" + d.boot : "");
    return d.date + " " + d.time;
  }

  var series = [{}, { label: pgT("logs.seriesLiters"), stroke: ffColor, fill: ffColor, paths: barPaths }];
  var seriesData = [xs, ys];

  ctx.innerHTML = "";
  dbChart = new uPlot({
    width: ctx.clientWidth || 600,
    height: ctx.clientHeight || 320,
    scales: { x: { time: false }, y: { range: function (u, lo, hi) { return [0, hi || 1]; } } },
    axes: [
      {
        values: function (u, splits) {
          return splits.map(function (i) {
            var ii = Math.round(i);
            return (ii >= 0 && ii < data.length) ? formatLabel(ii) : "";
          });
        },
        rotate: 45,
      },
      { label: pgT("logs.axisLiters") },
    ],
    series: series,
    cursor: { drag: { x: false, y: false } },
    legend: { show: true },
  }, seriesData, ctx);

}

// Matches original: function exportCSV()
function dbExportCSV() {
  if (!dbFilteredData.length) {
    showToast(pgT("logs.noDataToExport"), "error");
    return;
  }
  var csv = "Date,Time,Boot,Volume (L),Trigger,Extra FF,Extra PF\n";
  dbFilteredData.forEach(function (d) {
    csv +=
      d.date +
      "," +
      d.fullTime +
      "," +
      (d.boot || "") +
      "," +
      d.vol.toFixed(2) +
      "," +
      d.reason +
      "," +
      d.ff +
      "," +
      d.pf +
      "\n";
  });
  // Filename: deviceId_filters_date.csv  — exact match to original .ino
  var f = ST.deviceId || CFG.deviceId || "logger";
  var ft = getVal("eventFilter");
  if (ft !== "ALL") f += "_" + ft;
  var pt = getVal("pressFilter");
  if (pt !== "ALL") f += "_" + pt;
  var excZ = document.getElementById("excludeZero");
  if (excZ && excZ.checked) f += "_noZero";
  var sd = getVal("startDate");
  if (sd) f += "_from" + sd;
  var ed = getVal("endDate");
  if (ed) f += "_to" + ed;
  f += "_" + new Date().toISOString().slice(0, 10) + ".csv";
  var blob = new Blob([csv], { type: "text/csv" });
  var url = URL.createObjectURL(blob);
  var a = document.createElement("a");
  a.href = url;
  a.download = f;
  a.click();
  URL.revokeObjectURL(url);
}

// Export the dashboard uPlot canvas as a PNG. uPlot draws axes + series on a
// single canvas (the DOM legend is excluded); we composite it onto an opaque
// background so dark-mode exports don't come out transparent.
function dbExportPNG() {
  var src = dbChart && dbChart.ctx && dbChart.ctx.canvas;
  if (!src) {
    showToast(pgT("logs.noChartToExport"), "error");
    return;
  }
  var out = document.createElement("canvas");
  out.width = src.width;
  out.height = src.height;
  var ctx = out.getContext("2d");
  var panel = getComputedStyle(document.documentElement).getPropertyValue("--panel").trim();
  ctx.fillStyle = panel || "#ffffff";
  ctx.fillRect(0, 0, out.width, out.height);
  ctx.drawImage(src, 0, 0);
  var a = document.createElement("a");
  a.download = (ST.deviceId || "logger") + "_chart_" + new Date().toISOString().slice(0, 10) + ".png";
  a.href = out.toDataURL("image/png");
  a.click();
}

// ============================================================================
// ══ PAGE: FILES ══
// ============================================================================
function filesInit() {
  filesEditMode = false;
  currentFilesDir = "/";
  var hw = CFG.hardware || {};
  currentFilesStorage = hw.defaultStorageView === 1 ? "sdcard" : "internal";
  var list = document.getElementById("list");
  if (list && list.innerHTML.trim().length === 0) list.innerHTML = "<div style='padding:14px;color:var(--text-3)'>" + esc(pgT("files.loading")) + "</div>";
  filesRender();
}

// When a file was last written, by the device's clock, or a dash when it was
// written before that clock was set. `utcOffset` comes with a file from the
// other side of a summer/winter change.
function _fileWhen(f) {
  var ts = f.mtime;
  if (!ts) return "—";
  var off = f.utcOffset !== undefined ? +f.utcOffset : window.ST && ST.utcOffset !== undefined ? +ST.utcOffset : -new Date(ts * 1000).getTimezoneOffset() * 60;
  return new Date((ts + off) * 1000).toISOString().slice(0, 16).replace("T", " ");
}

function filesRender() {
  var tabs = document.getElementById("tabs");
  if (tabs) {
    tabs.innerHTML =
      '<button data-click="filesSetStorage" data-args=\'["internal"]\' class="' +
      (currentFilesStorage === "internal" ? "active" : "") +
      '"><span data-icon="microchip"></span> ' + esc(pgT("files.littlefs")) + '</button>' +
      '<button data-click="filesSetStorage" data-args=\'["sdcard"]\' class="' +
      (currentFilesStorage === "sdcard" ? "active" : "") +
      '"><span data-icon="hard-drive"></span> ' + esc(pgT("files.sdcard")) + '</button>';
  }

  var list = document.getElementById("list");
  if (list) {
    list.style.opacity = "0.5";
    list.style.pointerEvents = "none";
    list.style.transition = "opacity 0.15s ease";
  }

  var askedFor = currentFilesStorage + ":" + currentFilesDir;
  fetchWithTimeout(
    "/api/filelist?storage=" +
      currentFilesStorage +
      "&dir=" +
      encodeURIComponent(currentFilesDir),
    {}, 15000,
  )
    // An error's body has no files in it, which read as "this folder is empty".
    .then(writeAnswer)
    .then(function (d) {
      if (askedFor !== currentFilesStorage + ":" + currentFilesDir) return;   // moved on since
      if (d.error) throw new Error(d.error);
      var pct = d.percent || 0;
      setEl("files-usage", fmtBytes(d.used) + " / " + fmtBytes(d.total));
      setEl("files-pct", pct + "%");
      var bar = document.getElementById("bar");
      if (bar) {
        bar.style.width = pct + "%";
        bar.className = pct >= 70 ? "warn" : "";
      }

      var lbl = document.getElementById("files-dirLabel");
      if (lbl) {
        lbl.innerHTML =
          '<span class="mono">' +
          esc(currentFilesStorage === "sdcard" ? pgT("files.sdPrefix") : pgT("files.fsPrefix")) +
          "</span> " + esc(currentFilesDir);
      }
      var upBtn = document.getElementById("upBtn");
      if (upBtn) upBtn.style.display = currentFilesDir === "/" ? "none" : "";
      var btnEdit = document.getElementById("btnEdit");
      var btnDone = document.getElementById("btnDone");
      if (btnEdit) btnEdit.style.display = filesEditMode ? "none" : "";
      if (btnDone) btnDone.style.display = filesEditMode ? "" : "none";
      var tools = document.getElementById("editTools");
      if (tools) tools.style.display = filesEditMode ? "block" : "none";

      var list = document.getElementById("list");
      if (!list) return;
      list.style.opacity = "1";
      list.style.pointerEvents = "auto";
      var files = d.files || [];
      if (!files.length) {
        list.innerHTML = "";
        list.appendChild(emptyState({
          icon: "folder",
          title: pgT("files.emptyTitle"),
          msg: pgT("files.emptyMsg")
        }));
        return;
      }

      var rows = "";
      if (d.truncated) {
        rows +=
          '<tr><td colspan="5" style="color:var(--warn);font-size:11.5px;padding:6px 14px">' +
          esc(pgT("files.truncated")) +
          "</td></tr>";
      }
      files.forEach(function (f) {
        var icon = f.isDir
          ? '<span data-icon="folder"></span>'
          : (/\.gz$/i.test(f.name)
              ? '<span data-icon="file-archive"></span>'
              : (/\.(jsonl?|csv|txt|log)$/i.test(f.name)
                  ? '<span data-icon="file-text"></span>'
                  : '<span data-icon="file"></span>'));
        var nameCell = f.isDir
          ? '<a class="fname dir" data-click="filesEnterDir" data-args="' +
            esc(JSON.stringify([f.path])) + '">' + esc(f.name) + "</a>"
          : '<span class="fname">' + esc(f.name) + "</span>";
        var actions = "";
        if (!f.isDir) {
          actions +=
            '<a class="btn-mini" title="' + esc(pgT("files.download")) + '" href="/download?file=' +
            encodeURIComponent(f.path) +
            "&storage=" + currentFilesStorage + '">' +
            '<span data-icon="download"></span></a>';
        }
        if (filesEditMode) {
          if (!f.isDir) {
            actions +=
              '<button class="btn-mini" title="' + esc(pgT("files.moveRename")) + '" data-click="showMovePopup" data-args="' +
              esc(JSON.stringify([f.path, f.name])) + '">' +
              '<span data-icon="pencil"></span></button>';
          }
          actions +=
            '<button class="btn-mini warn" title="' + esc(pgT("common.delete")) + '" data-click="filesDelete" data-args="' +
            esc(JSON.stringify([f.path])) + '">' +
            '<span data-icon="trash-2"></span></button>';
        }
        rows +=
          '<tr><td style="width:32px">' + icon + "</td>" +
          "<td>" + nameCell +
            (f.isDir ? "" : '<span class="fmeta">' + fmtBytes(f.size) + (f.mtime ? " · " + esc(_fileWhen(f)) : "") + "</span>") + "</td>" +
          "<td>" + (f.isDir ? "—" : fmtBytes(f.size)) + "</td>" +
          "<td>" + esc(_fileWhen(f)) + "</td>" +
          '<td><div class="row-acts">' + actions + "</div></td></tr>";
      });
      list.innerHTML =
        '<table class="ftable">' +
        "<thead><tr><th></th><th>" + esc(pgT("files.colName")) + "</th><th>" + esc(pgT("files.colSize")) + "</th><th>" + esc(pgT("files.colModified")) + "</th><th></th></tr></thead>" +
        "<tbody>" + rows + "</tbody></table>";
      if (window.Icons && Icons.swap) Icons.swap(list);
    })
    .catch(function (e) {
      if (askedFor !== currentFilesStorage + ":" + currentFilesDir) return;   // moved on since
      var list = document.getElementById("list");
      if (list) {
        list.style.opacity = "1";
        list.style.pointerEvents = "auto";
        list.innerHTML =
          '<div style="padding:14px"><span class="text-danger">' +
          esc(pgT("files.listFailed", { error: e.message || String(e) })) + "</span> " +
          '<button type="button" class="btn" data-click="filesRender">' + esc(pgT("common.tryAgain")) + "</button></div>";
      }
    });
}

function filesSetStorage(s) {
  currentFilesStorage = s;
  currentFilesDir = "/";
  filesRender();
}
function filesEnterDir(d) {
  currentFilesDir = d;
  filesRender();
}
function filesGoUp() {
  var p = currentFilesDir.lastIndexOf("/");
  currentFilesDir = p <= 0 ? "/" : currentFilesDir.substring(0, p);
  filesRender();
}
function filesToggleEdit() {
  filesEditMode = !filesEditMode;
  filesRender();
}

// The answer of a file change: a stale token clears itself for the next try,
// and a refusal inside a 200 ({"ok":false}) is a failure like any other.
function _filesAnswer(r) {
  if (r.status === 403) window.__csrfToken = null;
  return writeAnswer(r);
}

function filesDelete(path) {
  // Undo flow: defer the DELETE request for 8 s.  If the user clicks Undo,
  // the request is never sent.  Matches Gmail-style "undo send" — the row
  // stays visible during the window which makes it obvious what's pending.
  var name = path.split("/").pop() || path;
  // The storage this row is on. By the time the 8 s are up the page may show
  // the other one, where the same path can be a different file.
  var storage = currentFilesStorage;
  if (typeof showUndoToast === "function") {
    showUndoToast(
      pgT("files.willDelete", { name: name }),
      pgT("files.pressUndoToKeep"),
      function () { /* user clicked Undo — no-op */ },
      { onCommit: function () { _filesPerformDelete(path, storage); } }
    );
  } else {
    if (!confirm(pgT("files.deleteConfirm", { path: path }))) return;
    _filesPerformDelete(path, storage);
  }
}

function _filesPerformDelete(path, storage) {
  getCsrfToken().then(function (token) {
    var url = "/delete?path=" + encodeURIComponent(path) +
              "&storage=" + storage +
              (token ? "&csrf=" + encodeURIComponent(token) : "");
    fetch(url, { method: "POST" })
      .then(_filesAnswer)
      .then(function () { if (currentPage === "files") filesRender(); })
      .catch(function (e) {
        showToast(pgT("files.deleteFailed", { name: path }), e.message || String(e), "err");
      });
  });
}

function filesUpload() {
  var inp = document.getElementById("fileInput");
  if (!inp || !inp.files.length) return;
  var files = inp.files,
    i = 0;
  var prog = document.getElementById("uploadProg");
  var bar = document.getElementById("uploadBar");
  var pct = document.getElementById("uploadPct");
  if (prog) prog.style.display = "block";
  function next() {
    if (i >= files.length) {
      if (prog) prog.style.display = "none";
      if (bar) bar.style.width = "0%";
      inp.value = "";
      filesRender();
      return;
    }
    var fd = new FormData();
    fd.append("path", currentFilesDir);
    fd.append("storage", currentFilesStorage);
    fd.append("file", files[i]);
    var xhr = new XMLHttpRequest();
    xhr.upload.onprogress = function (ev) {
      if (ev.lengthComputable) {
        var p = Math.round((ev.loaded / ev.total) * 100);
        if (bar) bar.style.width = p + "%";
        if (pct) pct.textContent = p + "%";
      }
    };
    xhr.onload = function () {
      // Non-200 (e.g. 403 stale CSRF, 507 full FS) must surface, not silently
      // advance to the next file as a false success.
      if (xhr.status !== 200) { xhr.onerror(); return; }
      i++;
      next();
    };
    xhr.onerror = function () {
      showToast(pgT("files.uploadFailed", { name: files[i].name }), "error");
      if (prog) prog.style.display = "none";
    };
    // /upload is CSRF-gated — append the token to the query string so the
    // file-browser upload isn't rejected with 403.
    getCsrfToken().then(function (token) {
      var url = "/upload?path=" + encodeURIComponent(currentFilesDir) +
                "&storage=" + encodeURIComponent(currentFilesStorage);
      if (token) url += "&csrf=" + encodeURIComponent(token);
      xhr.open("POST", url);
      xhr.send(fd);
    });
  }
  next();
}

function filesMkdir() {
  var name = document.getElementById("newFolder");
  if (!name || !name.value.trim()) return;
  getCsrfToken().then(function (token) {
    var url = "/mkdir?name=" + encodeURIComponent(name.value.trim()) +
              "&dir=" + encodeURIComponent(currentFilesDir) +
              "&storage=" + currentFilesStorage +
              (token ? "&csrf=" + encodeURIComponent(token) : "");
    fetch(url, { method: "POST" })
      .then(_filesAnswer)
      .then(function () {
        name.value = "";
        filesRender();
      })
      .catch(function (e) { showToast(pgT("files.genericError", { error: e }), "error"); });
  });
}

var mvSrcPath = "";
function showMovePopup(path, name) {
  mvSrcPath = path;
  var inp = document.getElementById("name");
  if (inp) inp.value = name;
  document.getElementById("movePopup").style.display = "flex";
}
function filesApplyMove() {
  var newName = getVal("name").trim(),
    destDir = getVal("dest");
  if (!newName) return;
  var url =
    "/move_file?src=" +
    encodeURIComponent(mvSrcPath) +
    "&newName=" +
    encodeURIComponent(newName) +
    "&storage=" +
    currentFilesStorage;
  if (destDir) url += "&destDir=" + encodeURIComponent(destDir);
  getCsrfToken().then(function (token) {
    if (token) url += "&csrf=" + encodeURIComponent(token);
    fetch(url, { method: "POST" })
      .then(_filesAnswer)
      .then(function () {
        document.getElementById("movePopup").style.display = "none";
        filesRender();
      })
      .catch(function (e) {
        showToast(pgT("files.genericError", { error: e }), "error");
      });
  });
}

// ============================================================================
// ══ PAGE: LIVE ══
// Transport: EventSource("/api/events") at 1 Hz with polling fallback.
// `liveLogsUpdate` polls /api/recent_logs every 3 s (separate channel
// from the SSE snapshot — the log feed is a tail buffer, not a stream).
// ============================================================================
function liveInit() {
  // Only live-chip exists in the markup — the old live-cpu/live-ip/live-net
  // setEl calls wrote to non-existent IDs and were removed.
  if (ST.chip) setEl("live-chip", ST.chip);

  var hint = document.getElementById("stateHint");
  if (hint) {
    // monitoringWindowSecs / firstLoopMonitoringWindowSecs were removed when
    // the flowmeter UI was consolidated into the per-sensor cards. The
    // generic state-machine outline still applies to legacy mode.
    // State names (IDLE / WAIT_FLOW / MONITORING) mirror the firmware's own
    // state-machine constants and stay untranslated in both languages.
    hint.textContent = pgT("live.stateHintText");
  }

  // Prefer Server-Sent Events; fall back to polling on error / unsupported.
  liveStartTransport();
  liveLogsUpdate();
  liveLogsTimer = setInterval(liveLogsUpdate, 3000);
}

var _liveKeepaliveTimer = null;

function liveStopKeepalive() {
  if (_liveKeepaliveTimer) clearTimeout(_liveKeepaliveTimer);
  _liveKeepaliveTimer = null;
}

function _liveResetKeepalive() {
  liveStopKeepalive();
  _liveKeepaliveTimer = setTimeout(function () {
    _liveKeepaliveTimer = null;
    if (currentPage !== "live") return;
    // No SSE event in 10 s — close and reopen the channel.
    if (liveES) { try { liveES.close(); } catch (e) {} liveES = null; }
    liveStartTransport();
  }, 10000);
}

function liveStartTransport() {
  // Always do one immediate fetch so the page is populated before the first
  // SSE tick (server pushes at 1 Hz).
  liveUpdate();

  if (typeof EventSource === "undefined") {
    liveStartPolling(500);
    return;
  }
  try {
    liveES = new EventSource("/api/events");
  } catch (e) {
    liveStartPolling(500);
    return;
  }
  _liveResetKeepalive();
  liveES.addEventListener("live", function (ev) {
    _liveResetKeepalive();
    // The channel works again: the polling that stood in for it stops.
    if (liveTimer) { clearInterval(liveTimer); liveTimer = null; }
    if (typeof setConnState === "function") setConnState(true);
    try { liveRender(JSON.parse(ev.data)); } catch (e) {}
  });
  liveES.onerror = function () {
    // Browser will auto-retry, but surface the disconnect and degrade to
    // polling if the SSE channel never recovers.
    var conn = document.getElementById("conn");
    if (conn) {
      conn.textContent = pgT("live.connReconnecting");
      conn.className = "text-warning";
    }
    if (typeof setConnState === "function") setConnState(false);
    if (!liveTimer) liveStartPolling(1000);
  };
}

function liveStartPolling(rate) {
  if (liveTimer) { clearInterval(liveTimer); }
  liveTimer = setInterval(liveUpdate, rate || 500);
}

function liveSetRate() {
    var rateEl = document.getElementById('live-refresh-rate');
    if (!rateEl) return;
    var rate = parseInt(rateEl.value, 10) || 500;
    // Manual rate override → close SSE and use polling at the chosen interval.
    // Its watchdog goes with it, or it would reopen the channel in 10 s.
    liveStopKeepalive();
    if (liveES) { try { liveES.close(); } catch (e) {} liveES = null; }
    liveStartPolling(rate);
}

var _liveInFlight = false;

// Polling fallback — kept identical in shape to the original upd() so the
// liveRender() body works for both EventSource and fetch results.
function liveUpdate() {
  if (_liveInFlight) return;
  _liveInFlight = true;
  fetchWithTimeout("/api/live")
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (d) {
      // Polling is the SSE fallback — a working poll must clear the offline
      // chip that the EventSource error handler set, or it sticks at
      // "Offline" while live telemetry visibly updates.
      if (typeof setConnState === "function") setConnState(true);
      liveRender(d);
    })
    .catch(function () {
      if (typeof setConnState === "function") setConnState(false);
      var conn = document.getElementById("conn");
      if (conn) {
        conn.textContent = pgT("live.connDisconnected");
        conn.className = "text-danger";
      }
    })
    .finally(function () { _liveInFlight = false; });
}

// Rolling flow-rate history for the Current-cycle chart (pulses/tick deltas)
var _liveFlowBuf = [];
var _liveFlowPrevPulses = null;
var _liveRingState = null;   // state name when the countdown started
var _liveRingTotal = 0;      // initial stateRemaining for that state

function liveRender(d) {
  if (!d) return;
  var conn = document.getElementById("conn");
  if (conn) {
    conn.textContent = pgT("live.connConnected");
    conn.className = "text-success";
  }

  setEl("live-time", d.time);
  setEl("live-trigger", d.trigger);
  setEl("live-cycleTime", d.cycleTime);
  setEl("live-pulses", d.pulses);
  setEl("live-liters", parseFloat(d.liters || 0).toFixed(2));
  setEl("live-ffCount", d.ffCount);
  setEl("live-pfCount", d.pfCount);
  setEl("live-boot", d.boot);
  setEl("live-heap", fmtBytes(d.heap));
  setEl("live-heapTotal", fmtBytes(d.heapTotal));
  setEl("live-uptime", d.uptime);
  if (d.fsTotal)
    setEl("live-storage", fmtBytes(d.fsUsed) + "/" + fmtBytes(d.fsTotal));
  // RAM/storage meter fills. d.heap is FREE heap, so the bar shows the used
  // fraction; > 85 % turns the fill amber via .bar > span.warn.
  function _fillBar(id, used, total) {
    var el = document.getElementById(id);
    if (!el || !total) return;
    var pct = Math.max(0, Math.min(100, Math.round(used / total * 100)));
    el.style.width = pct + "%";
    el.classList.toggle("warn", pct > 85);
  }
  if (d.heapTotal) _fillBar("live-heapBar", d.heapTotal - d.heap, d.heapTotal);
  if (d.fsTotal)   _fillBar("live-storageBar", d.fsUsed, d.fsTotal);

  var stClasses = {
    IDLE:       "sm-idle",
    WAIT_FLOW:  "sm-wait-flow",
    MONITORING: "sm-monitoring",
    DONE:       "sm-done",
  };
  var stEl = document.getElementById("state");
  if (stEl) {
    stEl.textContent = d.state || "–";
    stEl.className = stClasses[d.state] || "";
  }
  var remEl = document.getElementById("stateRem");
  if (remEl)
    remEl.textContent = d.stateRemaining >= 0 ? d.stateRemaining + "s" : "-";

  // State-machine countdown ring. Total duration isn't in the payload, so we
  // capture the first stateRemaining seen after each state change and treat it
  // as 100%. Ring empties as the countdown runs; full when no timer is active.
  var ring = document.getElementById("stateRing");
  if (ring) {
    var rem = +d.stateRemaining;
    if (!(rem >= 0)) {
      _liveRingState = null;
      ring.setAttribute("stroke-dashoffset", "0");        // idle: full ring
    } else {
      if (d.state !== _liveRingState || rem > _liveRingTotal) {
        _liveRingState = d.state;
        _liveRingTotal = rem || 1;
      }
      var frac = Math.max(0, Math.min(1, rem / _liveRingTotal));
      ring.setAttribute("stroke-dashoffset", String(Math.round(150 * (1 - frac))));
    }
  }

  // Current-cycle flow chart: plot pulses-per-tick deltas as a rolling line.
  var flow = document.getElementById("flowPath");
  if (flow) {
    var pulses = +d.pulses || 0;
    var delta = _liveFlowPrevPulses === null ? 0 : pulses - _liveFlowPrevPulses;
    _liveFlowPrevPulses = pulses;
    if (delta < 0) delta = 0;                  // counter reset = new cycle
    _liveFlowBuf.push(delta);
    if (_liveFlowBuf.length > 60) _liveFlowBuf.shift();
    var peak = 1;
    for (var fi = 0; fi < _liveFlowBuf.length; fi++)
      if (_liveFlowBuf[fi] > peak) peak = _liveFlowBuf[fi];
    var n = _liveFlowBuf.length, fpts = "";
    var fstep = n > 1 ? 600 / (n - 1) : 600;
    for (var fj = 0; fj < n; fj++) {
      var fx = (fj * fstep).toFixed(1);
      var fy = (70 - (_liveFlowBuf[fj] / peak) * 60).toFixed(1);
      fpts += (fj ? " " : "") + fx + "," + fy;
    }
    if (n === 1) fpts += " 600," + (70 - (_liveFlowBuf[0] / peak) * 60).toFixed(1);
    flow.setAttribute("points", fpts);
  }

  var _pressedTxt = pgT("live.pressed"), _releasedTxt = pgT("live.released");
  liveBtn("live-ff",   d.ff,   _pressedTxt, _releasedTxt, "live-on",   "live-idle");
  liveBtn("live-pf",   d.pf,   _pressedTxt, _releasedTxt, "live-on",   "live-idle");
  liveBtn("live-wifi", d.wifi, _pressedTxt, _releasedTxt, "live-wifi", "live-idle");

  var modeEl = document.getElementById("mode");
  if (modeEl) {
    if (d.mode === "online") modeEl.textContent = pgT("live.modeOnline");
    else if (d.mode === "webonly") modeEl.textContent = pgT("live.modeWebOnly");
    else modeEl.textContent = pgT("live.modeLoggingDefault");
  }

  if (d.time) setEl("headerTime", d.time.split(" ")[1] || d.time);
  updateFooter({ boot: d.boot, heap: d.heap, heapTotal: d.heapTotal });
}

function liveBtn(id, pressed, txtOn, txtOff, clsOn, clsOff) {
  var el = document.getElementById(id);
  if (!el) return;
  el.textContent = pressed ? txtOn : txtOff;
  el.className = "badge " + (pressed ? clsOn : clsOff);
}

// Enrol markup-reachable handlers (data-click / data-change / data-input /
// data-submit).  See core.js::Handlers for why the whitelist exists.
registerHandlers({
  filesRender: function () { filesRender(); },
  dbRangeChange: dbRangeChange,
  dbRefreshNow: dbRefreshNow,
  dbLoadData: dbLoadData,
  dbApplyFilters: dbApplyFilters,
  dbExportCSV: dbExportCSV,
  dbExportPNG: dbExportPNG,
  filesSetStorage: filesSetStorage,
  filesEnterDir: filesEnterDir,
  filesGoUp: filesGoUp,
  filesToggleEdit: filesToggleEdit,
  filesDelete: filesDelete,
  filesUpload: filesUpload,
  filesMkdir: filesMkdir,
  showMovePopup: showMovePopup,
  filesApplyMove: filesApplyMove,
  liveSetRate: liveSetRate,
  liveLogsFilter: liveLogsFilter,
  liveLogsFilterClear: liveLogsFilterClear,
});

// Matches original: function updLogs()
// Phase 5c-3: caches the rendered logs in `_liveLogsCache` so the filter
// input can re-render without re-fetching.  liveLogsFilter() reads the
// cache; liveLogsFilterClear() resets the input + re-renders.
var _liveLogsCache = [];
function liveLogsUpdate() {
  fetchWithTimeout("/api/recent_logs")
    .then(function (r) {
      return r.json();
    })
    .then(function (d) {
      _liveLogsCache = (d && d.logs) || [];
      _liveLogsRender();
    })
    .catch(function () {});
}

function _liveLogsRender() {
  var el = document.getElementById("logs");
  if (!el) return;
  var th = ST.theme || CFG.theme || {};
  var ffC = th.ffColor || "#3498db",
    pfC = th.pfColor || "#e74c3c",
    otC = th.otherColor || "#95a5a6";

  var filterEl = document.getElementById("logsFilter");
  var query = filterEl ? filterEl.value.trim().toLowerCase() : "";
  var rows = _liveLogsCache;
  if (query) {
    rows = rows.filter(function (l) {
      return (
        String(l.time).toLowerCase().indexOf(query) >= 0 ||
        String(l.trigger).toLowerCase().indexOf(query) >= 0 ||
        String(l.volume).toLowerCase().indexOf(query) >= 0 ||
        String(l.ff).toLowerCase().indexOf(query) >= 0 ||
        String(l.pf).toLowerCase().indexOf(query) >= 0
      );
    });
  }

  if (!rows.length) {
    el.innerHTML = "";
    el.appendChild(emptyState({
      icon: "activity",
      title: query ? pgT("live.noMatchesTitle") : pgT("live.noEntriesTitle"),
      msg: query
        ? pgT("live.noMatchesMsg")
        : pgT("live.noEntriesMsg")
    }));
    return;
  }

  var html =
    '<table style="width:100%;border-collapse:collapse;font-size:.75rem">';
  html +=
    '<tr style="background:var(--bg)"><th style="padding:6px;text-align:left">' + esc(pgT("live.colTime")) + '</th><th>' + esc(pgT("live.colTrigger")) + '</th><th>' + esc(pgT("live.colVolume")) + '</th><th>' + esc(pgT("live.colFF")) + '</th><th>' + esc(pgT("live.colPF")) + '</th></tr>';
  rows.forEach(function (l) {
    var trig = String(l.trigger || "");   // log rows may lack a trigger field
    var color =
      trig.indexOf("FF") >= 0
        ? ffC
        : trig.indexOf("PF") >= 0
          ? pfC
          : otC;
    var bg = hexToRgba(color, 0.15);
    html +=
      '<tr style="background:' + bg + '">' +
      '<td style="padding:6px">' + esc(l.time) + "</td>" +
      '<td style="color:' + color + ';font-weight:bold;text-align:center">' + esc(trig) + "</td>" +
      '<td style="text-align:center">' + esc(l.volume) + "</td>" +
      '<td style="text-align:center">' + esc(l.ff) + "</td>" +
      '<td style="text-align:center">' + esc(l.pf) + "</td></tr>";
  });
  html += "</table>";
  el.innerHTML = html;
}

function liveLogsFilter() { _liveLogsRender(); }
function liveLogsFilterClear() {
  var f = document.getElementById("logsFilter");
  if (f) f.value = "";
  _liveLogsRender();
}

