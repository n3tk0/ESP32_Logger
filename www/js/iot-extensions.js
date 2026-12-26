/**
 * /www/js/iot-extensions.js  —  IoT-first UI extensions
 *
 * Adds platform-mode awareness, Overview + Alerts pages (built as editable
 * card decks), sensor-diagnostics card (formerly the Health page),
 * compare-mode chips, the 4-step Add-Sensor wizard, and a
 * live-cycle section injected into the Sensors page when a flow-meter is
 * wired (legacy / hybrid modes).
 *
 * Depends on: core.js (ST, CFG, navigateTo, showToast, registerHandlers,
 *             Icons.swap, emptyState), icons.js, sensors.js (sensorsLoad),
 *             editable-deck.js (EditableDeck.mount).
 * Load order: after all other scripts in index.html.
 */

"use strict";

(function () {

  // ─── helpers ──────────────────────────────────────────────────────────────
  var root = document.documentElement;

  // Guarded i18n lookup — same idiom as nodes.js's ndT() / settings.js's sdT().
  // I18n.t() itself already falls back to English when a bg key is missing,
  // so the only thing to guard against here is i18n.js not having loaded yet.
  function ieT(key, vars) { return window.I18n ? I18n.t(key, vars) : key; }

  /** Small icon span understood by icons.js Icons.swap(). */
  function icon(name, cls) {
    var s = document.createElement("span");
    s.setAttribute("data-icon", name);
    if (cls) s.className = cls;
    return s;
  }

  /** Re-run icon swap on a subtree. */
  function reIcons(el) {
    if (window.Icons && Icons.swap) Icons.swap(el || document.body);
  }

  // ─── Platform-mode ────────────────────────────────────────────────────────
  // Read from CFG (loaded asynchronously by core.js).  Fall back to
  // localStorage cache, then 'continuous'.
  var MODES = ["legacy", "continuous", "hybrid"];

  function readMode() {
    // Real config from firmware
    if (window.CFG && CFG.platform && CFG.platform.mode &&
        MODES.indexOf(CFG.platform.mode) !== -1) {
      return CFG.platform.mode;
    }
    // Fall back to cached value
    try {
      var cached = localStorage.getItem("platformMode");
      if (cached && MODES.indexOf(cached) !== -1) return cached;
    } catch (e) {}
    return "continuous";
  }

  function applyMode(m) {
    root.dataset.mode = m;
    try { localStorage.setItem("platformMode", m); } catch (e) {}
    updateModePill(m);
    // Route to default page if the currently active one is now hidden
    routeToModeDefault(m);
  }

  // ─── Mode pill (sidebar header) ───────────────────────────────────────────
  var modePillEl = document.getElementById("modePill");

  function updateModePill(m) {
    if (!modePillEl) return;
    modePillEl.innerHTML = "";
    var ic = icon(m === "legacy" ? "moon" : m === "hybrid" ? "layers" : "activity");
    var txt = document.createElement("span");
    txt.textContent = m;
    modePillEl.appendChild(ic);
    modePillEl.appendChild(txt);
    reIcons(modePillEl);
  }

  // ─── Bootstrap: wait for CFG then apply mode ──────────────────────────────
  // core.js populates CFG asynchronously; poll briefly then settle.
  var _modeApplied = false;
  function tryApplyMode() {
    if (_modeApplied) return;
    // May be invoked early (synchronously from the loadPagePartial wrapper on a
    // direct #overview/#alerts load) before the poll interval fires — cancel it
    // so it doesn't run a redundant second pass.
    if (_modeTimer) { clearInterval(_modeTimer); _modeTimer = null; }
    var m = readMode();
    _modeApplied = true;
    applyMode(m);
    // Build dynamic pages now that we know the mode
    buildPages(m);
    // Inject compare-mode strip into sensor chart card
    injectCompareChips();
  }

  // Check every 80 ms until CFG is populated (max ~3 s)
  var _modeTimer = null;
  var _modeAttempts = 0;
  _modeTimer = setInterval(function () {
    _modeAttempts++;
    if ((window.CFG && Object.keys(CFG).length > 0) || _modeAttempts > 38) {
      clearInterval(_modeTimer);
      tryApplyMode();
    }
  }, 80);

  // ─── Mode-aware default page routing ──────────────────────────────────────
  function routeToModeDefault(m) {
    var active = document.querySelector(".page.active");
    if (!active) return;
    var allowed = (active.getAttribute("data-mode-show") || "").split(" ").filter(Boolean);
    if (allowed.length && allowed.indexOf(m) === -1) {
      var def = m === "legacy" ? "dashboard" : "overview";
      if (typeof navigateTo === "function") navigateTo(def);
    }
  }

  // ─── LAZY_PAGES sentinels ────────────────────────────────────────────────
  // core.js treats LAZY_PAGES[page] = 1 as "fetch /pages/<page>.html and
  // inject", and skips the fetch entirely when the value is the constant
  // INJECTED below.  Overview + Alerts are built in JS by buildPages(),
  // not stored on flash as partials, so we use the INJECTED marker.
  var INJECTED = 2;
  if (typeof LAZY_PAGES !== "undefined") {
    LAZY_PAGES.overview = INJECTED;
    LAZY_PAGES.alerts   = INJECTED;
    // Health page removed: diagnostics merged into Sensors as a deck card.
  }
  // Wrap loadPagePartial so the INJECTED sentinel short-circuits the fetch.
  if (typeof loadPagePartial === "function") {
    var _origLoad = loadPagePartial;
    window.loadPagePartial = function (page) {
      if (LAZY_PAGES[page] === INJECTED) {
        // overview/alerts are built by buildPages() inside tryApplyMode(),
        // which is normally deferred to the CFG-poll interval. On a direct load
        // or reload of #overview/#alerts, core.js calls navigateTo()
        // synchronously right after populating CFG — before that interval fires
        // — so the page element wouldn't exist yet and the router would fall
        // back to the settings hub. Build them now, synchronously, so the
        // element is present before navigateTo's promise resolves.
        if (!_modeApplied) tryApplyMode();
        return Promise.resolve();
      }
      return _origLoad(page);
    };
  }

  // ─── Build new pages ──────────────────────────────────────────────────────
  function buildPages(mode) {
    buildOverviewPage();
    buildAlertsPage();
    buildWizardModal();
    injectSensorsLiveCycle(mode);

    // Set default active page based on mode if no hash
    var hash = location.hash.replace("#", "");
    if (!hash || hash === "dashboard") {
      if (mode !== "legacy") {
        if (typeof navigateTo === "function") navigateTo("overview");
      }
    }
  }

  // ── Overview page ──────────────────────────────────────────────────────────
  // Built as an editable card deck (drag-reorder, resize, hide/library tray,
  // localStorage-persisted layout).  Each card type is registered with a
  // `render()` that returns the card's HTML; data is populated by ID-targeted
  // helpers (ovFillEnvironment etc.) AFTER every deck render.
  var _overviewDeck = null;
  var _overviewLastData = null;     // cached /api/latest payload
  var _overviewStatusData = null;   // cached /api/status payload
  var _overviewSensorList = null;   // cached /api/sensors list

  // ── Sensor-to-card binding (persisted in localStorage) ──────────────────────
  var OV_BIND_KEY = "esp32logger.overview.bindings";
  function _loadBindings() { try { return JSON.parse(localStorage.getItem(OV_BIND_KEY)) || {}; } catch (e) { return {}; } }
  function _saveBinding(cardId, sensorId) {
    var b = _loadBindings();
    if (sensorId) b[cardId] = sensorId; else delete b[cardId];
    try { localStorage.setItem(OV_BIND_KEY, JSON.stringify(b)); } catch (e) {}
  }
  function _getBinding(cardId) { return _loadBindings()[cardId] || ""; }

  // Registry: id → { title, icon, render(card) → HTML string }
  //
  // `title` is an i18n KEY, not text.  render() is a function, so the ieT()
  // calls inside it run afresh on every render and follow the language;
  // `title` is a property of a module-level literal, evaluated once at
  // <script defer> time, so resolving it here would pin the deck's card names
  // and its edit-mode tray to whichever language loaded first.
  // editable-deck.js resolves it at render time instead (metaTitle there).
  var OVERVIEW_REGISTRY = {
    aqi: {
      title: "iotExt.cardAqiTitle", icon: "wind",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="wind"></span> ' + esc(ieT("iotExt.cardAqiTitle")) + '</div>' +
            '<div style="display:flex;align-items:center;gap:6px">' +
              '<select class="ov-sensor-pick" id="ov-aqi-pick" data-card-bind="aqi" title="' + esc(ieT("iotExt.assignPmSensor")) + '"><option value="">' + esc(ieT("iotExt.auto")) + '</option></select>' +
              '<span class="badge dim" id="aqi-badge">—</span>' +
            '</div>' +
          '</div>' +
          '<div class="card-body" style="padding:0">' +
            '<div class="aqi-card">' +
              '<div class="aqi-gauge">' +
                '<svg viewBox="0 0 120 120">' +
                  '<circle class="aqi-track" cx="60" cy="60" r="50"/>' +
                  '<circle class="aqi-fill" id="aqi-arc" cx="60" cy="60" r="50" stroke-dasharray="314" stroke-dashoffset="314"/>' +
                '</svg>' +
                '<div class="aqi-center">' +
                  '<div class="aqi-label" id="aqi-gauge-label">AQI</div>' +
                  '<div class="aqi-score" id="aqi-score">—</div>' +
                  '<div class="aqi-quality" id="aqi-quality">—</div>' +
                '</div>' +
              '</div>' +
              '<div class="aqi-breakdown" id="aqi-breakdown">' +
                '<div class="aqi-bar"><div class="aqi-bar-name">PM2.5</div><div class="aqi-bar-track"><div class="aqi-bar-fill" id="aqi-pm25" style="width:0%;background:var(--ok)"></div></div><div class="aqi-bar-val" id="aqi-pm25v">—</div></div>' +
                '<div class="aqi-bar"><div class="aqi-bar-name">PM10</div><div class="aqi-bar-track"><div class="aqi-bar-fill" id="aqi-pm10" style="width:0%;background:var(--ok)"></div></div><div class="aqi-bar-val" id="aqi-pm10v">—</div></div>' +
                '<div class="aqi-bar"><div class="aqi-bar-name" id="aqi-tvoc-name">TVOC</div><div class="aqi-bar-track"><div class="aqi-bar-fill" id="aqi-tvoc" style="width:0%;background:var(--ok)"></div></div><div class="aqi-bar-val" id="aqi-tvocv">—</div></div>' +
                '<div class="aqi-bar" id="aqi-eco2-row" hidden><div class="aqi-bar-name" id="aqi-eco2-name">eCO₂</div><div class="aqi-bar-track"><div class="aqi-bar-fill" id="aqi-eco2" style="width:0%;background:var(--ok)"></div></div><div class="aqi-bar-val" id="aqi-eco2v">—</div></div>' +
              '</div>' +
            '</div>' +
          '</div>' +
        '</div>';
      },
    },
    environment: {
      title: "iotExt.cardEnvironmentTitle", icon: "thermometer",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="thermometer"></span> ' + esc(ieT("iotExt.cardEnvironmentTitle")) + '</div>' +
            '<select class="ov-sensor-pick" id="ov-env-pick" data-card-bind="environment" title="' + esc(ieT("iotExt.assignSensor")) + '"><option value="">' + esc(ieT("iotExt.auto")) + '</option></select>' +
          '</div>' +
          '<div class="card-body">' +
            '<div class="grid grid-3" style="gap:10px" id="ov-env-kpis">' +
              '<div class="kpi"><div class="kpi-l"><span data-icon="thermometer"></span> ' + esc(ieT("iotExt.temp")) + '</div><div class="kpi-v"><span class="num" id="ov-temp">—</span><span class="unit">°C</span></div><svg class="metric-spark-bg" id="ov-temp-spark" viewBox="0 0 100 36" preserveAspectRatio="none" aria-hidden="true"></svg></div>' +
              '<div class="kpi"><div class="kpi-l"><span data-icon="droplet"></span> ' + esc(ieT("iotExt.humidity")) + '</div><div class="kpi-v"><span class="num" id="ov-hum">—</span><span class="unit">%</span></div><svg class="metric-spark-bg" id="ov-hum-spark" viewBox="0 0 100 36" preserveAspectRatio="none" aria-hidden="true"></svg></div>' +
              '<div class="kpi"><div class="kpi-l"><span data-icon="gauge"></span> ' + esc(ieT("iotExt.pressure")) + '</div><div class="kpi-v"><span class="num" id="ov-pres">—</span><span class="unit">hPa</span></div><svg class="metric-spark-bg" id="ov-pres-spark" viewBox="0 0 100 36" preserveAspectRatio="none" aria-hidden="true"></svg></div>' +
            '</div>' +
          '</div>' +
        '</div>';
      },
    },
    energy: {
      title: "iotExt.cardEnergyTitle", icon: "zap",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="zap"></span> ' + esc(ieT("iotExt.cardEnergyTitle")) + '</div>' +
            '<select class="ov-sensor-pick" id="ov-energy-pick" data-card-bind="energy" title="' + esc(ieT("iotExt.assignSensor")) + '"><option value="">' + esc(ieT("iotExt.auto")) + '</option></select>' +
          '</div>' +
          '<div class="card-body">' +
            '<div class="energy-grid" id="ov-energy-grid">' +
              '<div class="energy-tile live"><div class="energy-tile-l">' + esc(ieT("iotExt.voltage")) + '</div><div class="energy-tile-v"><span id="ov-volt">—</span><span class="u">V</span></div></div>' +
              '<div class="energy-tile live"><div class="energy-tile-l">' + esc(ieT("iotExt.current")) + '</div><div class="energy-tile-v"><span id="ov-amp">—</span><span class="u">A</span></div></div>' +
              '<div class="energy-tile live"><div class="energy-tile-l">' + esc(ieT("iotExt.power")) + '</div><div class="energy-tile-v"><span id="ov-power">—</span><span class="u">W</span></div></div>' +
              '<div class="energy-tile"><div class="energy-tile-l">' + esc(ieT("iotExt.today")) + '</div><div class="energy-tile-v"><span id="ov-kwh-day">—</span><span class="u">kWh</span></div></div>' +
              '<div class="energy-tile"><div class="energy-tile-l">' + esc(ieT("iotExt.thisWeek")) + '</div><div class="energy-tile-v"><span id="ov-kwh-week">—</span><span class="u">kWh</span></div></div>' +
              '<div class="energy-tile"><div class="energy-tile-l">' + esc(ieT("iotExt.thisMonth")) + '</div><div class="energy-tile-v"><span id="ov-kwh-month">—</span><span class="u">kWh</span></div></div>' +
            '</div>' +
          '</div>' +
        '</div>';
      },
    },
    water: {
      title: "iotExt.cardWaterTitle", icon: "droplets",
      render: function () {
        return '<div class="card" data-mode-show="legacy hybrid">' +
          '<div class="card-head"><div class="card-title"><span data-icon="droplets"></span> ' + esc(ieT("iotExt.water")) + '</div>' +
            '<select class="ov-sensor-pick" id="ov-water-pick" data-card-bind="water" title="' + esc(ieT("iotExt.assignSensor")) + '"><option value="">' + esc(ieT("iotExt.auto")) + '</option></select></div>' +
          '<div class="card-body" style="display:flex;flex-direction:column;gap:14px">' +
            '<div><div class="form-label">' + esc(ieT("iotExt.currentCycle")) + '</div>' +
            '<div class="mono" style="font-size:28px;font-weight:700"><span id="ov-water-today">—</span><span style="font-size:13px;color:var(--text-3);margin-left:4px">L</span></div></div>' +
            '<div style="display:flex;justify-content:space-between;font-size:12px"><span style="color:var(--text-3)">' + esc(ieT("iotExt.totalPulses")) + '</span><span class="mono" id="ov-water-events">—</span></div>' +
          '</div>' +
        '</div>';
      },
    },
    outdoor: {
      title: "iotExt.cardOutdoorTitle", icon: "cloud-rain",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head"><div class="card-title"><span data-icon="cloud-rain"></span> ' + esc(ieT("iotExt.cardOutdoorTitle")) + '</div>' +
            '<select class="ov-sensor-pick" id="ov-outdoor-pick" data-card-bind="outdoor" title="' + esc(ieT("iotExt.assignSensor")) + '"><option value="">' + esc(ieT("iotExt.auto")) + '</option></select></div>' +
          '<div class="card-body" style="display:flex;flex-direction:column;gap:14px">' +
            '<div><div style="color:var(--text-3);font-size:11px;text-transform:uppercase;letter-spacing:.05em">' + esc(ieT("iotExt.rainToday")) + '</div>' +
            '<div class="mono" style="font-size:28px;font-weight:700"><span id="ov-rain">—</span><span style="font-size:13px;color:var(--text-3);margin-left:4px">mm</span></div></div>' +
            '<div style="display:flex;justify-content:space-between;font-size:12px"><span style="color:var(--text-3)">' + esc(ieT("iotExt.wind")) + '</span><span class="mono" id="ov-wind">—</span></div>' +
          '</div>' +
        '</div>';
      },
    },
    alertFeed: {
      title: "iotExt.cardRecentAlertsTitle", icon: "bell",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="bell"></span> ' + esc(ieT("iotExt.cardRecentAlertsTitle")) + '</div>' +
            '<a class="mono" style="font-size:11px;color:var(--accent);cursor:pointer" data-click="navPage" data-page="alerts">' + esc(ieT("iotExt.viewAll")) + '</a>' +
          '</div>' +
          '<div class="card-body" style="padding:0" id="ov-alert-feed">' +
            '<div class="empty" style="padding:20px"><span class="empty-title">' + esc(ieT("iotExt.noAlerts")) + '</span></div>' +
          '</div>' +
        '</div>';
      },
    },
    sensorsList: {
      title: "iotExt.cardActiveSensorsTitle", icon: "thermometer",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="thermometer"></span> ' + esc(ieT("iotExt.cardActiveSensorsTitle")) + '</div>' +
            '<a class="mono" style="font-size:11px;color:var(--accent);cursor:pointer" data-click="navPage" data-page="sensors">' + esc(ieT("iotExt.allSensors")) + '</a>' +
          '</div>' +
          '<div class="card-body" id="ov-sensors-list" style="display:flex;flex-direction:column;gap:6px">' +
            '<div class="empty" style="padding:20px"><span class="empty-title">' + esc(ieT("common.loading")) + '</span></div>' +
          '</div>' +
        '</div>';
      },
    },
    diagnostics: {
      title: "iotExt.cardDiagnosticsTitle", icon: "heart-pulse",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="heart-pulse"></span> ' + esc(ieT("iotExt.cardDiagnosticsTitle")) + '</div>' +
            '<span class="mono" style="font-size:11px;color:var(--text-3)" id="hl-summary">—</span>' +
          '</div>' +
          '<div class="card-body" id="ov-diagnostics-body">' +
            '<div class="health-grid" id="health-grid">' +
              '<div class="empty" style="padding:20px"><span class="empty-title">' + esc(ieT("iotExt.loadingSensorHealth")) + '</span></div>' +
            '</div>' +
          '</div>' +
        '</div>';
      },
    },
  };

  var OVERVIEW_DEFAULTS = [
    { id: "aqi",         span: 6 },
    { id: "environment", span: 6 },
    { id: "energy",      span: 8 },
    { id: "outdoor",     span: 4 },
    { id: "alertFeed",   span: 6 },
    { id: "sensorsList", span: 6 },
  ];

  function buildOverviewPage() {
    if (document.getElementById("page-overview")) return;

    var page = document.createElement("section");
    page.className = "page";
    page.id = "page-overview";
    page.setAttribute("data-mode-show", "continuous hybrid");

    page.innerHTML =
      '<div class="page-head">' +
        '<div>' +
          '<h1 class="page-title"><span data-icon="layout-grid"></span> ' + esc(ieT("chrome.navOverview")) + '</h1>' +
          '<div class="page-sub" id="ov-sub">' + esc(ieT("iotExt.overviewSubLoading")) + '</div>' +
        '</div>' +
        '<div class="page-actions">' +
          '<button class="btn" id="ovRefreshBtn" title="' + esc(ieT("iotExt.refreshReadingsHint")) + '"><span data-icon="refresh-cw"></span> ' + esc(ieT("iotExt.refreshReadings")) + '</button>' +
          '<div class="page-actions-deck" data-role="deck-toolbar"></div>' +
          '<button class="btn" id="ovAddSensorBtn"><span data-icon="plus"></span> ' + esc(ieT("iotExt.addSensor")) + '</button>' +
        '</div>' +
      '</div>' +
      '<div class="deck" id="overview-deck"></div>';

    // Mount inside <main id="main-content"> (the grid's "main" area), not
    // <body> — otherwise the page renders outside the .app grid, below the
    // sidebar. Matches where the inlined .page sections live.
    (document.getElementById("main-content") || document.body).appendChild(page);
    reIcons(page);

    var addBtn = document.getElementById("ovAddSensorBtn");
    if (addBtn) addBtn.addEventListener("click", function () { openWizard(); });
    var refBtn = document.getElementById("ovRefreshBtn");
    if (refBtn) refBtn.addEventListener("click", function () {
      if (refBtn.disabled) return;
      refBtn.disabled = true;
      refBtn.classList.add("busy");
      // Sparklines are drawn once per card; forget that so they refetch too.
      _sparkCache = {};
      [].forEach.call(document.querySelectorAll("#page-overview svg.metric-spark-bg"), function (svg) { svg.dataset.drawnFor = ""; });
      populateOverview(true).then(function () {
        refBtn.disabled = false;
        refBtn.classList.remove("busy");
      });
    });

    _overviewDeck = window.EditableDeck.mount({
      pageId:   "overview",
      container: document.getElementById("overview-deck"),
      registry:  OVERVIEW_REGISTRY,
      defaults:  OVERVIEW_DEFAULTS,
      toolbar:   page.querySelector('[data-role="deck-toolbar"]'),
      // "Group by sensor": one heading per sensor over its metric cards.
      groupBy:   function (cardId) {
        var src = _ovCardSensor[cardId];
        // "outside · Remote node", as the Sensors page heads its groups.
        if (!src) return null;
        var same = String(src.name || "").toLowerCase() === String(src.id).toLowerCase();
        return { key: src.id, label: src.id, sub: same ? "" : src.name, icon: "cpu" };
      },
      groupLabel: "iotExt.groupBySensor",
      toolbarExtra: _ovAutoRefreshControl,
      onEdit:    function () { /* re-apply cached data after render */
        if (_overviewLastData)   _applyOverviewData(_overviewLastData);
        if (_overviewStatusData) ovFillWaterCached(_overviewStatusData);
        ovFillAlertFeed();
        if (_overviewHealthData) renderHealthGrid(_overviewHealthData);
        if (_overviewSensorList) _populateSensorPickers(_overviewSensorList);
      },
    });

    populateOverview();
    _ovAutoRefreshArm();
  }

  // ── Auto-refresh ───────────────────────────────────────────────────────────
  // The readings again every so often, chosen while customising, per browser.
  // Never under 5 s: every round is a request the device answers from a small
  // heap. Off by default, as the page has always been. A round starts only
  // once the last one is in, and only while the Overview is the page shown
  // and the tab is visible.
  // The same setting drives the Sensors page (sensors.js).
  var OV_AUTO_KEY = AUTO_REFRESH_KEY;
  var OV_AUTO_MIN_S = AUTO_REFRESH_MIN_S;
  var OV_AUTO_CHOICES = [0, 5, 10, 30, 60, 300];
  var _ovAutoTimer = null, _ovAutoBusy = false, _ovAutoSparkAt = 0;
  var _ovAutoSeconds = autoRefreshSeconds;
  function _ovAutoRefreshArm() {
    if (_ovAutoTimer) { clearTimeout(_ovAutoTimer); _ovAutoTimer = null; }
    var sec = _ovAutoSeconds();
    if (!sec) return;
    _ovAutoTimer = setTimeout(_ovAutoTick, sec * 1000);
  }
  function _ovAutoTick() {
    _ovAutoTimer = null;
    var shown = (typeof currentPage === "undefined" || currentPage === "overview") &&
                document.visibilityState !== "hidden";
    if (!shown || _ovAutoBusy) { _ovAutoRefreshArm(); return; }
    _ovAutoBusy = true;
    // The sparklines are an hour wide: asked for again once a minute at most,
    // and drawn whole (they have already swept in).
    if (Date.now() - _ovAutoSparkAt >= 60000) {
      _ovAutoSparkAt = Date.now();
      [].forEach.call(document.querySelectorAll("#page-overview svg.metric-spark-bg"),
                      function (svg) { svg.dataset.drawnFor = ""; });
    }
    populateOverview(false).then(function () {
      _ovAutoBusy = false;
      _ovAutoRefreshArm();
    }, function () { _ovAutoBusy = false; _ovAutoRefreshArm(); });
  }
  function _ovAutoRefreshControl() {
    var wrap = document.createElement("label");
    wrap.className = "deck-autorefresh";
    wrap.title = ieT("iotExt.autoRefreshHint");
    var sel = document.createElement("select");
    sel.className = "input";
    sel.id = "ovAutoRefresh";
    var cur = _ovAutoSeconds();
    OV_AUTO_CHOICES.forEach(function (sec) {
      var o = document.createElement("option");
      o.value = String(sec);
      o.textContent = sec === 0 ? ieT("iotExt.autoRefreshOff")
                    : sec < 60 ? sec + " s" : (sec / 60) + " min";
      if (sec === cur) o.selected = true;
      sel.appendChild(o);
    });
    sel.addEventListener("change", function () {
      var v = parseInt(sel.value, 10) || 0;
      if (v && v < OV_AUTO_MIN_S) v = OV_AUTO_MIN_S;
      try { localStorage.setItem(OV_AUTO_KEY, String(v)); } catch (e) {}
      _ovAutoRefreshArm();
    });
    var span = document.createElement("span");
    span.innerHTML = '<span data-icon="refresh-cw"></span> ' + esc(ieT("iotExt.autoRefresh"));
    wrap.appendChild(span);
    wrap.appendChild(sel);
    return wrap;
  }

  function _normalizeLatest(data) {
    if (Array.isArray(data)) return data;
    var items = (data && data.items) || [];
    var map = {};
    items.forEach(function (it) {
      if (!it) return;
      if (!map[it.id]) map[it.id] = { id: it.id, type: it.type || "", readings: {}, units: {}, late: {} };
      map[it.id].readings[it.metric] = it.value;
      map[it.id].units[it.metric] = it.unit;
      if (it.q === 3) map[it.id].late[it.metric] = 1;   // QUALITY_ERROR: failed, or a node gone quiet
    });
    return Object.keys(map).map(function (k) { return map[k]; });
  }

  function _applyOverviewData(data) {
    var normalized = _normalizeLatest(data);
    ovFillEnvironment(normalized);
    ovFillEnergy(normalized);
    ovFillAQI(normalized);
    ovFillOutdoor(normalized);
    _ovHideEmpty(normalized);
    ovFillSensorList(normalized);
    ovFillSensorCards(data);
  }

  /** Populate Overview with real /api/latest data. */
  // `force` (the Refresh button) skips getSensors()' short cache. Resolves
  // once readings and the sensor list are both in, failed or not.
  function populateOverview(force) {
    // Subtitle is updated below once getSensors() resolves — /api/status does
    // not include a sensorCount field so we cannot read it here up-front.

    // One more try when the body does not parse (a firmware from before the
    // 503 cut a reply short instead; fetchWithTimeout already retries a 503):
    // otherwise the Overview stays empty until the next Refresh.
    function getLatest() {
      return fetchWithTimeout("/api/latest", {}, 15000)
        .then(function (r) { return r.ok ? r.json() : null; })
        .catch(function () { return null; });
    }
    var pLatest = getLatest()
      .then(function (data) {
        return data || new Promise(function (res) { setTimeout(res, 1500); }).then(getLatest);
      })
      .then(function (data) {
        if (!data) return;
        _overviewLastData = data;
        _applyOverviewData(data);
      })
      .catch(function () {});

    // /api/live only feeds the Water card, which shows in legacy and hybrid
    // mode alone (data-mode-show): in continuous mode nothing reads it.
    if (document.documentElement.dataset.mode !== "continuous") ovFillWater();
    ovFillAlertFeed();

    // Fetch sensor list — populates pickers, dynamic cards, AND diagnostics
    var pSensors = getSensors(force ? { maxAgeMs: 0 } : undefined)
      .then(function (data) {
        var sensors = (data && data.sensors) || [];
        _overviewSensorList = sensors;
        _overviewHealthData = sensors;
        _populateSensorPickers(sensors);
        _registerDynamicSensorCards(sensors);
        renderHealthGrid(sensors);
        ovFillSensorList();
        // Update subtitle now that we know the real sensor count
        var sub = document.getElementById("ov-sub");
        var on = sensors.filter(function (s) { return s && s.status !== "disabled"; });
        var bad = on.filter(function (s) { return s.status === "error" || s.status === "err"; }).length;
        if (sub) {
          sub.textContent = ieT(on.length - bad === 1 ? "iotExt.overviewSubCount" : "iotExt.overviewSubCountPlural", { n: on.length - bad }) +
            (bad ? " · " + ieT("iotExt.overviewSubBad", { n: bad }) : "");
        }
        // Which readings are current depends on the list; the widgets may
        // have been filled before it came.
        if (bad && _overviewLastData) _applyOverviewData(_overviewLastData);
      })
      .catch(function () {
        var grid = document.getElementById("health-grid");
        if (grid) {
          grid.innerHTML = "";
          grid.appendChild(emptyState({ icon: "heart-pulse", title: ieT("iotExt.unableToLoad"), msg: ieT("iotExt.couldNotReachSensors") }));
        }
      });
    return Promise.all([pLatest, pSensors]);
  }

  // ── Background sparkline drawer for Overview metric tiles ──────────────────
  // Every card asking in the same turn shares ONE /api/sparks request (the
  // device answers one series after another, one connection and one reply),
  // where each card used to make its own /api/data request: nine on a
  // two-sensor Collector, the larger part of what an Overview load asked a
  // C3 for. Each placeholder is drawn once per (sensor::metric); the dataset
  // guard avoids refetching on every poll.
  function _ovQueueSpark(svg, sensorId, metric) {
    if (!svg || !sensorId || !metric) return;
    var key = sensorId + "::" + metric;
    if (svg.dataset.drawnFor === key) return;  // already drawn for this binding
    svg.dataset.drawnFor = key;
    _ovFetchSpark(svg, sensorId, metric);
  }

  function _ovFetchSpark(svg, sensorId, metric) {
    var key = sensorId + "::" + metric;
    return sparkSeries(sensorId, metric)
      .then(function (res) {
        if (!res || !Array.isArray(res.data) || res.data.length < 2) return;
        var min = Infinity, max = -Infinity, ys = [];
        res.data.forEach(function (pt) {
          if (pt && pt.v !== undefined) {
            var v = Number(pt.v);
            if (!isNaN(v)) { if (v < min) min = v; if (v > max) max = v; ys.push(v); }
          }
        });
        if (ys.length < 2) return;
        var meta = ovMetricMeta(metric);
        var lo = min, hi = max;
        var span = sparkRange(ys);
        min = span.lo; max = span.hi;
        // Counts and concentrations start at zero, so a small wobble is not
        // drawn as a cliff (PM2.5 1.5 -> 1.2 filled the whole card).
        if (meta.z && min > 0) min = 0;
        var range = max - min; if (range < 1e-9) range = 1;
        var stepX = 100 / (ys.length - 1), line = "", area = "M 0,36";
        for (var j = 0; j < ys.length; j++) {
          var x = (j * stepX).toFixed(1);
          var y = (34 - sparkK(ys[j], min, range) * 30).toFixed(1);
          line += (j ? " " : "") + x + "," + y;
          area += " L " + x + "," + y;
        }
        area += " L 100,36 Z";
        // Swept in, oldest to newest, the first time it is shown (sparkDraw, core.js).
        sparkDraw(svg, "ov:" + key,
          '<path d="' + area + '" fill="currentColor" opacity="0.13"></path>' +
          '<polyline points="' + line + '" fill="none" stroke="currentColor" stroke-width="1" opacity="0.55" vector-effect="non-scaling-stroke"></polyline>');
        var card = svg.closest ? svg.closest(".ov-metric-card") : null;
        var scale = card && card.querySelector(".ov-spark-scale");
        if (scale) {
          scale.textContent = "↓" + ovFmtValue(metric, lo) + "  ↑" + ovFmtValue(metric, hi) + " · " + ieT("iotExt.sparkWindow");
          scale.title = ieT("iotExt.sparkScaleHint");
        }
      })
      .catch(function () { svg.dataset.drawnFor = ""; });  // allow retry on failure
  }

  // Scan the overview deck for dynamic-card spark placeholders and draw them.
  function ovDrawCardSparks() {
    var nodes = document.querySelectorAll(".ov-card-spark[data-sensor]");
    [].forEach.call(nodes, function (svg) {
      _ovQueueSpark(svg, svg.getAttribute("data-sensor"), svg.getAttribute("data-metric"));
    });
  }

  function ovFillEnvironment(data) {
    var envSensor = _ovWidgetSensor("environment", data);
    _ovAutoNote("environment", envSensor && [envSensor.id]);
    if (!envSensor) return;
    var r = envSensor.readings || {};
    var t = document.getElementById("ov-temp");
    var h = document.getElementById("ov-hum");
    var p = document.getElementById("ov-pres");
    if (t && r.temperature !== undefined) t.textContent = r.temperature.toFixed(1);
    if (h && r.humidity !== undefined) h.textContent = Math.round(r.humidity);
    if (p && r.pressure !== undefined) p.textContent = Math.round(r.pressure);

    // Draw background sparklines now that the bound sensor id is known
    if (envSensor.id) {
      _ovQueueSpark(document.getElementById("ov-temp-spark"), envSensor.id, "temperature");
      _ovQueueSpark(document.getElementById("ov-hum-spark"),  envSensor.id, "humidity");
      _ovQueueSpark(document.getElementById("ov-pres-spark"), envSensor.id, "pressure");
    }
  }

  // The picker's "Auto" names what Auto has chosen: "Auto: outside".
  function _ovAutoNote(cardId, ids) {
    var sel = document.querySelector('.ov-sensor-pick[data-card-bind="' + cardId + '"]');
    var opt = sel && sel.options[0];
    if (!opt) return;
    if (_getBinding(cardId)) ids = [];
    var names = (ids || []).filter(function (x, i, a) { return x && a.indexOf(x) === i; }).join(", ");
    opt.textContent = names ? ieT("iotExt.autoFrom", { names: names }) : ieT("iotExt.auto");
    // Its own hint comes back once a sensor is picked or none reports.
    if (sel.dataset.hint === undefined) sel.dataset.hint = sel.title;
    sel.title = names || sel.dataset.hint;
  }

  // The first of `names` the sensor reports, as a number; undefined if none.
  // The firmware's metric names are what the sensors call them
  // (voltage_vrms, current_arms, rain_total, wind_speed); the short ones are
  // kept for other sources.
  function _ovMetric(s, names) {
    var r = (s && s.readings) || {};
    for (var i = 0; i < names.length; i++) if (typeof r[names[i]] === "number") return r[names[i]];
    return undefined;
  }

  // Which metrics feed each Overview widget. A widget none of the sensors
  // has data for is hidden (see _ovHideEmpty), and a sensor is picked for a
  // widget by these, not by its id or type.
  var OV_WIDGET_METRICS = {
    aqi:         ["pm25", "pm2_5", "pm10", "tvoc", "tvoc_est", "co2", "eco2", "iaq"],
    environment: ["temperature", "humidity", "pressure"],
    // Mains only: a plain "voltage" is as likely a battery as the grid.
    energy:      ["voltage_vrms", "current_arms", "power"],
    outdoor:     ["rain_total", "rain", "wind_speed", "wind"],
  };

  // Whether a reading is a current one: not marked bad, and not the last
  // value a sensor gave before it began to fail.
  function _ovLive(s, metric) {
    if (s.late && s.late[metric]) return false;
    var info = (_overviewSensorList || []).filter(function (x) { return x && x.id === s.id; })[0];
    return !info || (info.status !== "error" && info.status !== "err" && info.status !== "disabled");
  }

  // The sensor a widget shows: the one assigned to it (null while that one
  // is not reporting, rather than another in its place), else the one that
  // reports the most of its metrics, the first of those on a tie (a BME280
  // before a lone DS18B20 for Environment).
  function _ovWidgetSensor(id, data) {
    var binding = _getBinding(id), found = null, best = 0;
    if (!Array.isArray(data)) return null;
    if (binding) {
      data.forEach(function (s) { if (s.id === binding) found = s; });
      return found;
    }
    var names = OV_WIDGET_METRICS[id];
    data.forEach(function (s) {
      var n = 0;
      // One that is reporting now goes before any that has stopped.
      for (var i = 0; i < names.length; i++) {
        if (_ovMetric(s, [names[i]]) !== undefined) n += _ovLive(s, names[i]) ? 100 : 1;
      }
      if (n > best) { best = n; found = s; }
    });
    return found;
  }

  // Hide the widgets with nothing to show (no sensor assigned and none
  // reporting their metrics), and show them again once one does. Only from
  // a /api/latest that answered: while it loads, everything stays.
  function _ovHideEmpty(data) {
    var deck = document.getElementById("overview-deck");
    if (!deck || deck.classList.contains("editing")) return;
    var changed = false;
    Object.keys(OV_WIDGET_METRICS).forEach(function (id) {
      var slot = deck.querySelector('.deck-slot[data-id="' + id + '"]');
      if (!slot) return;
      // An assigned sensor that is not reporting leaves the widget up, empty:
      // it was asked for, and the dashes say that sensor is quiet.
      var hide = !_getBinding(id) && !_ovWidgetSensor(id, data);
      if (slot.hidden !== hide) { slot.hidden = hide; changed = true; }
    });
    if (changed && _overviewDeck && _overviewDeck.repack) _overviewDeck.repack();
  }

  function ovFillEnergy(data) {
    var energySensor = _ovWidgetSensor("energy", data);
    _ovAutoNote("energy", energySensor && [energySensor.id]);
    if (!energySensor) return;
    var setE = function (id, v, suffix) {
      var el = document.getElementById(id);
      if (el && v !== undefined) el.textContent = (typeof v === "number" ? v.toFixed(1) : v) + (suffix || "");
    };
    setE("ov-volt",  _ovMetric(energySensor, ["voltage_vrms", "voltage"]), "");
    setE("ov-amp",   _ovMetric(energySensor, ["current_arms", "current"]), "");
    setE("ov-power", _ovMetric(energySensor, ["power"]),                   "");
  }

  function ovFillAQI(data) {
    // Sensors are found by the metrics they report, not by their type, so a
    // node's PM sensor or BME680 (type "remote") counts as much as a wired
    // one. The assigned sensor, when there is one, answers first with any
    // metric it has; the others fill in what it does not have, by the order
    // of preference (a real TVOC sensor before a BME680's estimate, a PM
    // sensor before the IAQ).
    var binding = _getBinding("aqi");
    var list = Array.isArray(data) ? data.filter(function (s) { return s && s.readings; }) : [];
    var bound = null;
    list.forEach(function (s) { if (binding && s.id === binding) bound = s; });
    var from = function (s, metrics) {
      for (var j = 0; j < metrics.length; j++) {
        var v = s.readings[metrics[j]];
        if (typeof v === "number" && isFinite(v) && _ovLive(s, metrics[j])) return { metric: metrics[j], value: v, id: s.id };
      }
      return null;
    };
    var pick = function (groups) {
      var g, i, f;
      if (bound) for (g = 0; g < groups.length; g++) if ((f = from(bound, groups[g]))) return f;
      for (g = 0; g < groups.length; g++)
        for (i = 0; i < list.length; i++) if ((f = from(list[i], groups[g]))) return f;
      return null;
    };
    var pm25 = pick([["pm25", "pm2_5"]]);
    var pm10 = pick([["pm10"]]);
    var tvoc = pick([["tvoc"], ["tvoc_est"]]);
    // eCO₂ only from a sensor that reports it (SGP30/ENS160) or a real CO₂
    // sensor; a BME680 alone gets no row rather than its TVOC restated.
    var co2  = pick([["co2"], ["eco2"]]);
    var dial = pick([["pm25", "pm2_5"], ["iaq"]]);
    _ovAutoNote("aqi", [dial, pm25, pm10, tvoc, co2].map(function (f) { return f && f.id; }));

    // The dial: an AQI from PM2.5 (EPA linear interpolation simplified);
    // without a PM sensor, the BME680's IAQ (0..500, BSEC bands).
    var score = null, level = 0, pct = 0, gaugeLabel = "AQI";
    if (dial && dial.metric !== "iaq") {
      score = Math.min(500, Math.round((dial.value / 35.4) * 100));
      level = score < 50 ? 0 : score < 100 ? 1 : 2;
      pct = Math.min(1, score / 300);
    } else if (dial) {
      score = Math.round(dial.value);
      level = score <= 100 ? 0 : score <= 200 ? 1 : 2;
      pct = Math.min(1, score / 500);
      gaugeLabel = "IAQ";
    }
    var scoreEl = document.getElementById("aqi-score");
    var quality = document.getElementById("aqi-quality");
    var badge = document.getElementById("aqi-badge");
    var arc = document.getElementById("aqi-arc");
    var gl = document.getElementById("aqi-gauge-label");
    if (gl) gl.textContent = gaugeLabel;
    if (score !== null && scoreEl) {
      scoreEl.textContent = score;
      var label = [ieT("iotExt.aqiGood"), ieT("iotExt.aqiModerate"), ieT("iotExt.aqiPoor")][level];
      var cls   = ["aqi-good", "aqi-mod", "aqi-poor"][level];
      var color = ["var(--ok)", "var(--warn)", "var(--err)"][level];
      if (quality) { quality.textContent = label; quality.className = "aqi-quality " + cls; }
      if (badge)   { badge.textContent = label.toUpperCase(); badge.className = "badge " + ["ok", "warn", "err"][level]; }
      if (arc) {
        arc.setAttribute("stroke-dashoffset", (314 * (1 - pct)).toFixed(1));
        arc.style.stroke = color;
      }
    } else if (scoreEl) {
      // Whatever fed the dial has gone quiet: no old verdict in its place.
      scoreEl.textContent = "—";
      if (quality) { quality.textContent = "—"; quality.className = "aqi-quality"; }
      if (badge)   { badge.textContent = "—"; badge.className = "badge dim"; }
      if (arc) arc.setAttribute("stroke-dashoffset", "314");
    }
    var fill = function (barId, valId, found, max, unit) {
      var b = document.getElementById(barId); var v = document.getElementById(valId);
      if (!found) {
        if (b) b.style.width = "0%";
        if (v) v.textContent = "—";
        return;
      }
      if (b) b.style.width = Math.min(100, (found.value / max) * 100).toFixed(0) + "%";
      if (v) v.textContent = found.value.toFixed(found.value >= 100 ? 0 : 1) + " " + unit;
    };
    fill("aqi-pm25", "aqi-pm25v", pm25, 75, "µg");
    fill("aqi-pm10", "aqi-pm10v", pm10, 150, "µg");
    fill("aqi-tvoc", "aqi-tvocv", tvoc, 500, "ppb");
    var tvocName = document.getElementById("aqi-tvoc-name");
    if (tvocName) {
      var est = !!(tvoc && tvoc.metric === "tvoc_est");
      tvocName.textContent = est ? "TVOC ≈" : "TVOC";
      if (est) tvocName.title = ieT("iotExt.tvocEstHint"); else tvocName.removeAttribute("title");
    }
    var co2Row = document.getElementById("aqi-eco2-row");
    if (co2Row) co2Row.hidden = !co2;
    var co2Name = document.getElementById("aqi-eco2-name");
    if (co2Name && co2) co2Name.textContent = co2.metric === "co2" ? "CO₂" : "eCO₂";
    fill("aqi-eco2", "aqi-eco2v", co2, 2000, "ppm");
  }

  function ovFillOutdoor(data) {
    var outdoorSensor = _ovWidgetSensor("outdoor", data);
    _ovAutoNote("outdoor", outdoorSensor && [outdoorSensor.id]);
    if (!outdoorSensor) return;
    var rain = _ovMetric(outdoorSensor, ["rain_total", "rain"]);
    var wind = _ovMetric(outdoorSensor, ["wind_speed", "wind"]);
    var rainEl = document.getElementById("ov-rain");
    var windEl = document.getElementById("ov-wind");
    if (rainEl && rain !== undefined) rainEl.textContent = rain.toFixed(1);
    if (windEl && wind !== undefined) windEl.textContent = wind.toFixed(1);
  }

  function ovFillWater() {
    // Pull from /api/live — that endpoint has `liters` (current cycle) and
    // `totalPulses` (cumulative this boot).  The previous code read
    // `todayVol`/`todayEvents` from /api/status, but the firmware never
    // emits those fields, so the card always showed "—".
    fetchWithTimeout("/api/live", {}, 15000)
      .then(function (r) { return r.ok ? r.json() : null; })
      .then(function (d) {
        if (!d) return;
        _overviewStatusData = d;
        ovFillWaterCached(d);
      })
      .catch(function () {});
  }
  function ovFillWaterCached(d) {
    var today  = document.getElementById("ov-water-today");
    var pulses = document.getElementById("ov-water-events");
    if (today  && typeof d.liters      === "number") today.textContent  = d.liters.toFixed(2);
    if (pulses && d.totalPulses !== undefined)       pulses.textContent = d.totalPulses;
  }

  // One row per sensor: its name and status from /api/sensors, and every
  // metric it reported in /api/latest. The status is the sensor's own — the
  // readings carry none, so a sensor in error used to read OK here.
  var _ovSensorReadings = null;   // last _normalizeLatest() result

  function ovFillSensorList(data) {
    if (data) _ovSensorReadings = data;
    var list = document.getElementById("ov-sensors-list");
    if (!list) return;
    var byId = {};
    (_ovSensorReadings || []).forEach(function (s) { if (s) byId[s.id] = s; });
    var rows = _overviewSensorList
      ? _overviewSensorList.filter(function (s) { return s && s.status !== "disabled"; })
      : (_ovSensorReadings || []);
    if (!rows.length) {
      list.innerHTML = "";
      list.appendChild(emptyState({ icon: "thermometer", title: ieT("iotExt.noSensors"), msg: ieT("iotExt.addSensorToStart") }));
      return;
    }
    list.innerHTML = rows.map(function (s) {
      var got = byId[s.id] || {};
      var r = got.readings || {}, u = got.units || {};
      var metrics = (s.metrics && s.metrics.length) ? s.metrics.map(function (m) { return typeof m === "string" ? m : m && m.id; })
                                                    : Object.keys(r);
      var cells = metrics.filter(function (m) { return m; }).map(function (m) {
        var has = r[m] !== undefined && r[m] !== null;
        return '<span class="ov-sl-m" title="' + esc(m) + '">' +
                 '<span class="ov-sl-l">' + esc(ovMetricLabel(m)) + '</span> ' +
                 '<span class="ov-sl-v">' + (has ? esc(ovFmtValue(m, r[m])) : "—") + '</span>' +
                 (has ? '<span class="ov-sl-u">' + esc(ovUnit(m, u[m])) + '</span>' : '') +
               '</span>';
      }).join("");
      var badge = "";
      if (s.status) {
        var st = s.status === "ok" ? "ok" : "err";
        var txt = s.status === "ok" ? "OK" : "ERR";
        badge = '<span class="badge ' + st + '"' + (s.status_detail ? ' title="' + esc(s.status_detail) + '"' : '') + '>' + txt + '</span>';
      }
      var sub = s.id && s.name && s.name !== s.id ? s.id + (s.type ? " · " + s.type : "") : (s.type || "");
      return '<div class="ov-sl-row">' +
               '<div class="ov-sl-head">' +
                 '<span class="ov-sl-name">' + esc(s.name || s.id) + '</span>' +
                 (sub ? '<span class="ov-sl-id">' + esc(sub) + '</span>' : '') +
                 badge +
               '</div>' +
               (cells ? '<div class="ov-sl-ms">' + cells + '</div>' : '') +
             '</div>';
    }).join("");
  }

  function ovFillAlertFeed() {
    var feed = document.getElementById("ov-alert-feed");
    if (!feed) return;

    // What was read within the last minute, else asked for again: kept for
    // good, an alert that fired after the page load never showed here.
    var history = _alertsData && Date.now() - _alertsAt < 60000 && _alertsData.history;
    if (history) {
      _renderOverviewAlertFeed(feed, history);
    } else {
      _fetchAlerts().then(_alertsShow).catch(function () {});
    }
  }

  function _renderOverviewAlertFeed(feed, history) {
    if (!history || !history.length) {
      feed.innerHTML = '<div class="empty" style="padding:20px"><span class="empty-title">' + esc(ieT("iotExt.noAlerts")) + '</span></div>';
      return;
    }
    // Newest first, capped at 5 rows
    feed.innerHTML = history.slice().reverse().slice(0, 5).map(_alertFeedRow).join("");
  }

  // ── Sensor picker & dynamic card helpers ────────────────────────────────────

  // How each metric is shown on an Overview card: icon, decimals, display
  // unit (null keeps the one the sensor reports, prettified) and whether its
  // sparkline starts at zero (counts / concentrations). The label is i18n key
  // iotExt.m_<metric>; a metric with no key is shown as "Some metric".
  // Decimals follow the Kindle table (src/web/KindleSlots.h), one more for PM.
  var OV_METRIC = {
    temperature:     { i: "thermometer", d: 1, u: "°C" },
    humidity:        { i: "droplet",     d: 0, u: "%" },
    humidity_amb:    { i: "droplet",     d: 0, u: "%" },
    dew_point:       { i: "droplets",    d: 1, u: "°C" },
    pressure:        { i: "gauge",       d: 0, u: "hPa" },
    iaq:             { i: "heart-pulse", d: 0, u: "",    z: 1 },
    aqi:             { i: "heart-pulse", d: 0, u: "",    z: 1 },
    tvoc:            { i: "cloud-fog",   d: 0, u: "ppb", z: 1 },
    tvoc_est:        { i: "cloud-fog",   d: 0, u: "ppb", z: 1 },
    co2:             { i: "cloud-fog",   d: 0, u: "ppm", z: 1 },
    eco2:            { i: "cloud-fog",   d: 0, u: "ppm", z: 1 },
    pm1:             { i: "wind",        d: 1, u: "µg/m³", z: 1 },
    pm25:            { i: "wind",        d: 1, u: "µg/m³", z: 1 },
    pm4:             { i: "wind",        d: 1, u: "µg/m³", z: 1 },
    pm10:            { i: "wind",        d: 1, u: "µg/m³", z: 1 },
    lux:             { i: "sun",         d: 0, u: "lx",  z: 1 },
    uv_index:        { i: "sun",         d: 1, u: "",    z: 1 },
    rain_rate:       { i: "cloud-rain",  d: 1, u: "mm/h", z: 1 },
    rain_total:      { i: "cloud-rain",  d: 1, u: "mm",  z: 1 },
    wind_speed:      { i: "wind",        d: 1, u: "m/s", z: 1 },
    wind_direction:  { i: "wind",        d: 0, u: "°" },
    moisture_pct:    { i: "droplets",    d: 0, u: "%" },
    moisture_raw:    { i: "droplets",    d: 0, u: "" },
    distance:        { i: "activity",    d: 1, u: "cm" },
    uva:             { i: "sun",         d: 0, u: "",    z: 1 },
    uvb:             { i: "sun",         d: 0, u: "",    z: 1 },
    white:           { i: "sun",         d: 0, u: "",    z: 1 },
    voltage_raw:     { i: "zap",         d: 0, u: "" },
    current_raw:     { i: "zap",         d: 0, u: "" },
    device_status:   { i: "activity",    d: 0, u: "" },
    flow_rate:       { i: "droplets",    d: 1, u: "L/min", z: 1 },
    volume:          { i: "droplets",    d: 1, u: "L",   z: 1 },
    voltage_vrms:    { i: "zap",         d: 1, u: "V" },
    current_arms:    { i: "zap",         d: 2, u: "A",   z: 1 },
    battery_voltage: { i: "battery",     d: 2, u: "V" },
    battery_percent: { i: "battery",     d: 0, u: "%" },
    rssi:            { i: "wifi",        d: 0, u: "dBm" },
  };
  var OV_UNIT = { "C": "°C", "ug/m3": "µg/m³", "deg": "°", "Ohm": "Ω", "lux": "lx" };

  function ovMetricMeta(metric) { return OV_METRIC[metric] || {}; }
  function ovMetricLabel(metric) {
    var key = "iotExt.m_" + metric;
    var out = ieT(key);
    if (out && out !== key) return out;
    var s = String(metric || "").replace(/_/g, " ");
    return s.charAt(0).toUpperCase() + s.slice(1);
  }
  function ovUnit(metric, raw) {
    var u = ovMetricMeta(metric).u;
    if (u !== undefined) return u;
    return OV_UNIT[raw] || raw || "";
  }
  function ovFmtValue(metric, v) {
    var n = Number(v);
    if (isNaN(n)) return String(v);
    var d = ovMetricMeta(metric).d;
    if (d !== undefined) return n.toFixed(d);
    var s = n.toFixed(2);
    return s.indexOf(".") !== -1 ? s.replace(/\.?0+$/, "") : s;
  }
  // For the other pages (the Export page's openSenseMap fields).
  window.MetricText = { label: ovMetricLabel, unit: ovUnit, fmt: ovFmtValue };

  function _metricIcon(metric) {
    var meta = ovMetricMeta((metric || "").toLowerCase());
    return meta.i || "activity";
  }
  // cardId -> { id, name } of the sensor behind a dynamic metric card, for
  // the deck's "group by sensor".
  var _ovCardSensor = {};

  function _populateSensorPickers(sensors) {
    var picks = document.querySelectorAll(".ov-sensor-pick");
    if (!picks.length) return;
    var bindings = _loadBindings();
    for (var i = 0; i < picks.length; i++) {
      var sel = picks[i];
      var cardId = sel.dataset.cardBind;
      var saved = bindings[cardId] || "";
      sel.innerHTML = '<option value="">' + esc(ieT("iotExt.auto")) + '</option>';
      sensors.forEach(function (s) {
        var opt = document.createElement("option");
        opt.value = s.id;
        opt.textContent = (s.name || s.id) + " (" + (s.type || "?") + ")";
        if (s.id === saved) opt.selected = true;
        sel.appendChild(opt);
      });
      if (!sel.dataset.wired) {
        sel.dataset.wired = "1";
        sel.addEventListener("change", function () {
          _saveBinding(this.dataset.cardBind, this.value);
          if (_overviewLastData) _applyOverviewData(_overviewLastData);
        });
      }
    }
    // The lists were just rebuilt, without what "Auto" stands for.
    if (_overviewLastData) _applyOverviewData(_overviewLastData);
  }

  function _registerDynamicSensorCards(sensors) {
    // Build the set of valid dynamic cards for the CURRENT sensor list.
    var valid = {};
    sensors.forEach(function (s) {
      if (!s || s.status === "disabled") return;
      (s.metrics || []).forEach(function (m) {
        valid["sensor__" + s.id + "__" + m] = { name: s.name || "", metric: m, id: s.id };
      });
    });

    var changed = 0;

    // Prune dynamic cards whose sensor/metric no longer exists (removed,
    // disabled, or renamed) so the Add-Card tray and saved layouts don't keep
    // stale tiles. Only touches the dynamic "sensor__" namespace.
    Object.keys(OVERVIEW_REGISTRY).forEach(function (k) {
      if (k.indexOf("sensor__") === 0 && !valid[k]) {
        delete OVERVIEW_REGISTRY[k];
        delete _ovCardSensor[k];
        changed++;
      }
    });

    // Register newly-seen sensor metrics.
    Object.keys(valid).forEach(function (cardId) {
      if (OVERVIEW_REGISTRY[cardId]) return;
      changed++;
      var sName = valid[cardId].name, m = valid[cardId].metric, sId = valid[cardId].id;
      _ovCardSensor[cardId] = { id: sId, name: sName };
      OVERVIEW_REGISTRY[cardId] = {
        // The sensor's id is the name its owner gave it ("outside"); the
        // plugin name ("Remote node") only says what kind of device it is.
        // A function, so the Customise thumbnails follow a language switch.
        title: function () { return sId + " · " + ovMetricLabel(m); },
        icon: _metricIcon(m),
        render: function () {
          return '<div class="card ov-metric-card">' +
            '<div class="card-head">' +
              '<div class="card-title" title="' + esc(m) + '"><span data-icon="' + esc(_metricIcon(m)) + '"></span> ' + esc(ovMetricLabel(m)) + '</div>' +
              '<span class="ov-metric-src" title="' + esc(sName) + '">' + esc(sId) + '</span>' +
            '</div>' +
            '<div class="card-body ov-metric-body">' +
              '<span class="ov-metric-value" id="ov-sm-' + esc(cardId) + '-v">—</span>' +
              '<span class="ov-metric-unit" id="ov-sm-' + esc(cardId) + '-u"></span>' +
              '<span class="ov-spark-scale"></span>' +
            '</div>' +
            '<svg class="metric-spark-bg ov-card-spark" data-sensor="' + esc(sId) + '" data-metric="' + esc(m) + '" viewBox="0 0 100 36" preserveAspectRatio="none" aria-hidden="true"></svg>' +
          '</div>';
        },
      };
    });

    // Reload deck so previously-saved dynamic cards appear / pruned ones drop,
    // and the Add Card library tray reflects the current sensor set.
    if (changed > 0 && _overviewDeck && _overviewDeck.reloadCards) {
      _overviewDeck.reloadCards();
      if (_overviewLastData)   _applyOverviewData(_overviewLastData);
      if (_overviewStatusData) ovFillWaterCached(_overviewStatusData);
      ovFillAlertFeed();
      if (_overviewHealthData) renderHealthGrid(_overviewHealthData);
      if (_overviewSensorList) _populateSensorPickers(_overviewSensorList);
    }
  }

  function ovFillSensorCards(data) {
    var items = (data && data.items) || [];
    if (!items.length && Array.isArray(data)) {
      data.forEach(function (s) {
        if (!s) return;
        var r = s.readings || {};
        Object.keys(r).forEach(function (m) {
          items.push({ id: s.id, metric: m, value: r[m], unit: (s.units && s.units[m]) || "" });
        });
      });
    }
    items.forEach(function (it) {
      if (!it) return;
      var cardId = "sensor__" + it.id + "__" + it.metric;
      var vEl = document.getElementById("ov-sm-" + cardId + "-v");
      var uEl = document.getElementById("ov-sm-" + cardId + "-u");
      if (vEl && it.value !== undefined && it.value !== null) {
        vEl.textContent = ovFmtValue(it.metric, it.value);
      }
      if (uEl) uEl.textContent = ovUnit(it.metric, it.unit);
    });

    // Draw background sparklines for any dynamic sensor-metric cards on the deck
    ovDrawCardSparks();
  }

  // ── Alerts page ────────────────────────────────────────────────────────────
  // Same editable-deck treatment as Overview: each card type registered with
  // a render(), populated by ID after every deck render.
  var _alertsDeck = null;
  var _alertsData = null;   // cached /api/alerts payload
  var _alertsAt = 0;        // when it was read

  var ALERTS_REGISTRY = {
    kpiRules: {
      title: "iotExt.kpiRulesTitle", icon: "list-checks",
      render: function () {
        return '<div class="kpi"><div class="kpi-l"><span data-icon="list-checks"></span> ' + esc(ieT("iotExt.rules")) + '</div><div class="kpi-v"><span class="num" id="al-total">—</span></div><div class="kpi-d" id="al-rule-d">—</div></div>';
      },
    },
    kpiFiring: {
      title: "iotExt.kpiFiringTitle", icon: "alert-triangle",
      render: function () {
        return '<div class="kpi"><div class="kpi-l"><span data-icon="alert-triangle"></span> ' + esc(ieT("iotExt.firing")) + '</div><div class="kpi-v" style="color:var(--err)"><span class="num" id="al-firing">0</span></div><div class="kpi-d">' + esc(ieT("iotExt.rightNow")) + '</div></div>';
      },
    },
    kpiToday: {
      title: "iotExt.kpiTodayTitle", icon: "clock",
      render: function () {
        return '<div class="kpi"><div class="kpi-l"><span data-icon="clock"></span> ' + esc(ieT("iotExt.last24h")) + '</div><div class="kpi-v"><span class="num" id="al-day-trips">0</span></div><div class="kpi-d">' + esc(ieT("iotExt.trips")) + '</div></div>';
      },
    },
    kpiSnoozed: {
      title: "iotExt.kpiSnoozedTitle", icon: "bell-off",
      render: function () {
        return '<div class="kpi"><div class="kpi-l"><span data-icon="bell-off"></span> ' + esc(ieT("iotExt.snoozed")) + '</div><div class="kpi-v"><span class="num" id="al-snoozed">0</span></div><div class="kpi-d">' + esc(ieT("iotExt.rightNow")) + '</div></div>';
      },
    },
    rules: {
      title: "iotExt.rulesListTitle", icon: "list-checks",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="list-checks"></span> ' + esc(ieT("iotExt.rules")) + '</div>' +
            '<input class="input" placeholder="' + esc(ieT("iotExt.filterRulesPh")) + '" id="al-filter" style="width:200px;height:28px"/>' +
          '</div>' +
          '<div class="card-body" style="padding:0" id="al-rules">' +
            '<div class="empty" style="padding:24px"><span class="empty-title">' + esc(ieT("common.loading")) + '</span></div>' +
          '</div>' +
        '</div>';
      },
    },
    history: {
      title: "iotExt.triggerHistoryTitle", icon: "history",
      render: function () {
        return '<div class="card">' +
          '<div class="card-head"><div class="card-title"><span data-icon="history"></span> ' + esc(ieT("iotExt.triggerHistoryTitle")) + '</div></div>' +
          '<div class="card-body" style="padding:0" id="al-history">' +
            '<div class="empty" style="padding:24px"><span class="empty-title">' + esc(ieT("common.loading")) + '</span></div>' +
          '</div>' +
        '</div>';
      },
    },
  };

  var ALERTS_DEFAULTS = [
    { id: "kpiRules",   span: 3 },
    { id: "kpiFiring",  span: 3 },
    { id: "kpiToday",   span: 3 },
    { id: "kpiSnoozed", span: 3 },
    { id: "rules",      span: 12 },
    { id: "history",    span: 12 },
  ];

  function buildAlertsPage() {
    if (document.getElementById("page-alerts")) return;

    var page = document.createElement("section");
    page.className = "page";
    page.id = "page-alerts";
    page.setAttribute("data-mode-show", "continuous hybrid");

    page.innerHTML =
      '<div class="page-head">' +
        '<div>' +
          '<h1 class="page-title"><span data-icon="bell-ring"></span> ' + esc(ieT("chrome.navAlerts")) + '</h1>' +
          '<div class="page-sub">' + esc(ieT("iotExt.alertsSub")) + '</div>' +
        '</div>' +
        '<div class="page-actions">' +
          '<div class="page-actions-deck" data-role="deck-toolbar"></div>' +
          '<button class="btn primary" data-click="alNewRule"><span data-icon="plus"></span> ' + esc(ieT("iotExt.newRule")) + '</button>' +
        '</div>' +
      '</div>' +
      '<div class="deck" id="alerts-deck"></div>';

    // Mount inside <main id="main-content"> (the grid's "main" area), not
    // <body> — otherwise the page renders outside the .app grid, below the
    // sidebar. Matches where the inlined .page sections live.
    (document.getElementById("main-content") || document.body).appendChild(page);
    reIcons(page);

    _alertsDeck = window.EditableDeck.mount({
      pageId:   "alerts",
      container: document.getElementById("alerts-deck"),
      registry:  ALERTS_REGISTRY,
      defaults:  ALERTS_DEFAULTS,
      toolbar:   page.querySelector('[data-role="deck-toolbar"]'),
      onEdit:    function () {
        // Re-bind the filter input + re-apply cached data after every render.
        _bindAlertsFilter();
        if (_alertsData) {
          _renderAlertRules(_alertsData.rules || []);
          _renderAlertHistory(_alertsData.history || []);
        }
      },
    });

    _bindAlertsFilter();
    _loadAlertsData();
    _alertPollStart();
  }

  function _bindAlertsFilter() {
    var fi = document.getElementById("al-filter");
    if (!fi || fi.dataset.bound === "1") return;
    fi.dataset.bound = "1";
    fi.addEventListener("input", function () {
      var q = fi.value.toLowerCase();
      var rules = document.querySelectorAll(".alert-rule");
      for (var i = 0; i < rules.length; i++) {
        rules[i].style.display = rules[i].textContent.toLowerCase().indexOf(q) !== -1 ? "" : "none";
      }
    });
  }

  // GET /api/alerts, one request for every caller while it is in flight: the
  // Alerts page (built with the others at load) and the Overview's feed both
  // ask for it during the same page load.
  var _alertsInflight = null;
  function _fetchAlerts() {
    if (_alertsInflight) return _alertsInflight;
    var p = _alertsInflight = fetchWithTimeout("/api/alerts", {}, 15000)
      .then(function (r) { return r.ok ? r.json() : Promise.reject(new Error("HTTP " + r.status)); })
      .then(function (d) {
        // "busy" comes as a 200 with an empty rule list. Taken for the real
        // one, the next save would have written that emptiness back.
        if (!d || d.ok === false || !Array.isArray(d.rules)) throw new Error((d && d.error) || "no rules");
        return d;
      });
    p.then(clear, clear);
    function clear() { if (_alertsInflight === p) _alertsInflight = null; }
    return p;
  }

  // Fetch GET /api/alerts and render rules + history from real firmware data.
  // `quiet`: a read behind the scenes, which leaves the page as it is if it
  // fails, or while a control in the list has the focus.
  function _loadAlertsData(quiet) {
    return _fetchAlerts()
      .then(function (data) {
        _alertsAt = Date.now();
        var rc = document.getElementById("al-rules");
        var at = document.activeElement;
        var inList = quiet && rc && rc.contains(at);
        // A list held open or a tick being changed would be lost in a redraw.
        // A button would not: it only has to get the focus back.
        if (inList && at.tagName !== "BUTTON") {
          _alertsData = data;
          _alertBadges(data.rules);
          return;
        }
        _alertsShow(data);
        if (inList) {
          var same = [].filter.call(rc.querySelectorAll("button"), function (b) {
            return b.dataset.click === at.dataset.click && b.dataset.args === at.dataset.args;
          })[0];
          if (same) same.focus({ preventScroll: true });
        }
      })
      .catch(function (err) {
        if (quiet) return;
        var msg = '<div class="empty" style="padding:24px"><span class="empty-title">' +
          esc(ieT("iotExt.alertsNotLoaded")) + '</span><div class="empty-sub">' + esc((err && err.message) || err) +
          '</div><button type="button" class="btn" data-click="alReload">' + esc(ieT("common.tryAgain")) + '</button></div>';
        var rc = document.getElementById("al-rules");
        var hc = document.getElementById("al-history");
        if (rc) rc.innerHTML = msg;
        if (hc) hc.innerHTML = msg;
      });
  }

  // Take `data` as the current rules and history, and show it everywhere.
  function _alertsShow(data) {
    _alertsData = data;
    _alertsAt = Date.now();
    _alertBadges(data.rules || []);
    _renderAlertRules(data.rules || []);
    _renderAlertHistory(data.history || []);
    var feed = document.getElementById("ov-alert-feed");
    if (feed) _renderOverviewAlertFeed(feed, data.history || []);
    var fi = document.getElementById("al-filter");
    if (fi && fi.value) fi.dispatchEvent(new Event("input"));
    // The cards were given their heights before the lists were in them.
    [_alertsDeck, _overviewDeck].forEach(function (d) { if (d) d.repack(); });
  }

  // core.js calls this on entering the page, which is built once at load.
  window.alertsOpen = function () {
    if (_alertsDeck && Date.now() - _alertsAt > 5000) _loadAlertsData(!!_alertsData);
  };

  // Render the rules list from API data and update KPI counters.
  function _renderAlertRules(rules) {
    var rc = document.getElementById("al-rules");
    if (!rc) return;

    if (!rules.length) {
      rc.innerHTML = '<div class="empty" style="padding:24px">' +
        '<span class="empty-title">' + esc(ieT("iotExt.noRulesConfigured")) + '</span>' +
        '<div class="empty-sub">' + esc(ieT("iotExt.noRulesConfiguredHint")) + '</div></div>';
      setEl("al-total",   0);
      setEl("al-firing",  0);
      setEl("al-snoozed", 0);
      setEl("al-rule-d",  ieT("iotExt.acrossSensors"));
      return;
    }

    var nowTs    = Math.floor(Date.now() / 1000);
    var firing   = 0;
    var snoozed  = 0;

    rc.innerHTML = rules.map(function (r) {
      var isSnoozed = r.snooze_until && r.snooze_until > nowTs;
      var isFiring  = r.enabled && r.firing && !isSnoozed;
      var state     = !r.enabled ? "off" : isSnoozed ? "snoozed" : (isFiring ? "firing" : "armed");
      if (isFiring)  firing++;
      if (isSnoozed) snoozed++;

      var expr = "";
      if (r.expr) {
        expr = esc(_ruleText(_ruleConds(r)) +
          (r.expr.duration_s ? " · " + ieT("iotExt.forSeconds", { n: r.expr.duration_s }) : ""));
      }

      var lastFired = r.last_fired
        ? _relTime(r.last_fired)
        : (r.lastFiredTs ? _relTime(r.lastFiredTs) : "—");

      var acts = (r.actions || []).map(function (a) {
        return '<span class="badge dim">' + esc(a === "toast" ? ieT("iotExt.actionToast") : a === "kindle" ? "Kindle" : a) + '</span>';
      }).join("");

      // role="group" + aria-label gives screen readers a single
      // announcement per row ("Rule X · firing") instead of reading the
      // state dot, the title, the expression, and the meta column
      // separately as disconnected fragments.
      var ariaLabel = (r.name || r.id || ieT("iotExt.rule")) + " · " + ieT("iotExt.state_" + state);
      var idArg = esc(JSON.stringify([r.id || ""]));
      var snooze = isSnoozed
        ? '<button class="btn-mini" data-click="alWakeRule" data-args="' + idArg + '" title="' + esc(ieT("iotExt.endSnooze")) +
          '" aria-label="' + esc(ieT("iotExt.endSnooze")) + '"><span data-icon="bell-ring"></span></button>'
        : '<select class="ar-snooze" data-snooze="' + esc(r.id || "") + '" aria-label="' + esc(ieT("iotExt.snooze")) + '"' +
          (r.enabled ? "" : " disabled") + '><option value="">' + esc(ieT("iotExt.snooze")) + '</option>' +
          [1, 8, 24].map(function (h) {
            return '<option value="' + h + '">' + esc(ieT("iotExt.snoozeHours", { n: h })) + '</option>';
          }).join("") + '</select>';
      return '<div class="alert-rule ' + state + '" role="group" ' +
              'aria-label="' + esc(ariaLabel) + '" data-id="' + esc(r.id || "") + '">' +
        '<span class="ar-state" aria-hidden="true"></span>' +
        '<div><div class="ar-name">' + esc(r.name || r.id || ieT("iotExt.rule")) + '</div>' +
          '<div class="ar-expr">' + expr + '</div></div>' +
        '<div class="ar-meta">' +
          '<span class="ar-last">' + esc(isSnoozed ? ieT("iotExt.snoozedUntil", { t: _clock(r.snooze_until) }) : lastFired) + '</span>' +
        '</div>' +
        '<div class="ar-actions">' + acts + snooze +
          '<button class="btn-mini" data-click="alEditRule" data-args="' + idArg + '" title="' + esc(ieT("iotExt.editRule")) +
            '" aria-label="' + esc(ieT("iotExt.editRule")) + '"><span data-icon="pencil"></span></button>' +
          '<button class="btn-mini warn" data-click="alDeleteRule" data-args="' + idArg + '" title="' + esc(ieT("iotExt.deleteRule")) +
            '" aria-label="' + esc(ieT("iotExt.deleteRule")) + '"><span data-icon="trash-2"></span></button>' +
          '<label class="switch" style="margin-left:4px" title="' + esc((r.enabled ? ieT("iotExt.disableRule") : ieT("iotExt.enableRule"))) + '">' +
            '<input type="checkbox"' + (r.enabled ? " checked" : "") + ' data-rule-id="' + esc(r.id || "") + '"/>' +
            '<span></span></label>' +
        '</div>' +
      '</div>';
    }).join("");

    rc.querySelectorAll('input[data-rule-id]').forEach(function (cb) {
      cb.addEventListener("change", function () {
        var ruleId = cb.dataset.ruleId, on = cb.checked;
        cb.disabled = true;
        _editRules(function (rules) {
          var r = _ruleById(rules, ruleId);
          if (r) r.enabled = on;
        }).catch(function (e) {
          cb.disabled = false;
          cb.checked = !on;
          _ruleSaveFailed(e);
        });
      });
    });
    rc.querySelectorAll('select[data-snooze]').forEach(function (sel) {
      sel.addEventListener("change", function () {
        _snoozeRule(sel.dataset.snooze, +sel.value || 0);
        sel.value = "";
      });
    });

    reIcons(rc);

    setEl("al-total",   rules.length);
    setEl("al-firing",  firing);
    setEl("al-snoozed", snoozed);
    setEl("al-rule-d",  ieT("iotExt.acrossSensors"));

  }

  // The sidebar's and the bell's count of rules firing now.
  function _alertBadges(rules) {
    var nowTs = Math.floor(Date.now() / 1000);
    var firing = rules.filter(function (r) {
      return r && r.enabled && r.firing && !(r.snooze_until > nowTs);
    }).length;
    ["alerts-badge", "topbar-alert-badge"].forEach(function (id) {
      var b = document.getElementById(id);
      if (!b) return;
      b.textContent = firing || "";
      b.style.display = firing ? "" : "none";
    });
  }

  // Render the history feed from API data and update the "Last 24 h" KPI.
  function _renderAlertHistory(history) {
    var hc = document.getElementById("al-history");
    if (!hc) return;

    // Count trips in the last 24 h regardless of list length
    var cutoff = Math.floor(Date.now() / 1000) - 86400;
    var trips24 = (history || []).filter(function (h) { return h && h.ts && h.ts >= cutoff; }).length;
    setEl("al-day-trips", trips24);

    if (!history.length) {
      hc.innerHTML = '<div class="empty" style="padding:24px">' +
        '<span class="empty-title">' + esc(ieT("iotExt.noAlertHistory")) + '</span></div>';
      return;
    }

    // Show newest-first (API returns oldest-first)
    hc.innerHTML = history.slice().reverse().map(_alertFeedRow).join("");
  }

  // ── "New rule" editor modal ────────────────────────────────────────────────
  // Whole-document replace: firmware's POST /api/alerts re-parses doc["rules"]
  // and persists, so we append locally and post the full array back.
  var ALERT_MAX_RULES = 8;   // mirrors firmware ALERT_MAX_RULES

  function _ruleModalClose() {
    var ov = document.getElementById("rule-modal");
    if (ov) ov.remove();
    if (_ruleKeys) { _ruleKeys(); _ruleKeys = null; }
  }
  var _ruleKeys = null;   // lets go of the keyboard (_dialogKeys)

  // ── Conditions ─────────────────────────────────────────────────────────────
  // A rule has one to three, all of which must hold: `expr` and the ones in
  // `and`. Each compares a reading ("above 70") or how far it has moved within
  // `window_s` ("drop": below the highest value in that time). "quiet" is about
  // the whole sensor: no metric, and `value` minutes without any reading.
  var ALERT_MAX_CONDS = 3;   // mirrors firmware ALERT_MAX_CONDS
  var ALERT_WINDOWS = [1800, 3600, 10800];
  var ALERT_OPS = { ">": "opAbove", ">=": "opAtOrAbove", "<": "opBelow", "<=": "opAtOrBelow", "==": "opEquals",
                    drop: "opDrop", rise: "opRise", quiet: "opQuiet" };
  // Ready-made rules. The pressure limits are the Met Office's "falling" (1.6)
  // and "falling quickly" (3.6 hPa in three hours). The fall comes before the
  // storm; the cold, damp air comes with it.
  var ALERT_READY = [
    { name: "stormSoon", conds: [
      { metric: "pressure", op: "drop", value: 3.6, window_s: 10800 },
      { metric: "humidity", op: ">", value: 70 }] },
    { name: "stormHere", conds: [
      { metric: "pressure", op: "drop", value: 1.6, window_s: 10800 },
      { metric: "humidity", op: "rise", value: 10, window_s: 3600 },
      { metric: "temperature", op: "drop", value: 3, window_s: 3600 }] },
    // Airing a room helps only while the air outside is cleaner, and dries it
    // only when that air holds less water: a dew point of 10 °C is about 38 %
    // at 25 °C. 30 and 60 % are the EPA's limits for a home; PM2.5 over 50 is
    // "poor" in the European index. The rest are estimates.
    { name: "airRoom", duration_s: 600, conds: [
      { metric: "iaq", op: ">", value: 150, inside: true },
      { metric: "pm25", op: "<", value: 25 }] },
    { name: "dampRoom", duration_s: 1800, conds: [
      { metric: "humidity", op: ">", value: 60, inside: true },
      { metric: "dew_point", op: "<", value: 10 }] },
    { name: "shutWindows", duration_s: 600, conds: [
      { metric: "pm25", op: ">", value: 50 }] },
    { name: "dryRoom", duration_s: 3600, conds: [
      { metric: "humidity", op: "<", value: 30, inside: true }] },
    { name: "iceOutside", conds: [
      { metric: "temperature", op: "<", value: 1 },
      { metric: "humidity", op: ">", value: 85 }] },
    { name: "nodeSilent", conds: [
      { metric: "", op: "quiet", value: 30 }] },
  ];

  function _ruleConds(rule) { return rule && rule.expr ? [rule.expr].concat(rule.and || []) : []; }
  function _isChange(op) { return op === "drop" || op === "rise"; }
  function _windowText(s) {
    return s % 3600 ? ieT("iotExt.windowMin", { n: Math.round(s / 60) }) : ieT("iotExt.windowHours", { n: s / 3600 });
  }
  function _quietText(min) {
    min = min < 10 ? Math.round(min * 10) / 10 : Math.round(min);
    return ieT("iotExt.condQuiet", { w: min < 120 ? ieT("iotExt.windowMin", { n: min })
                                                 : ieT("iotExt.windowHours", { n: Math.round(min / 6) / 10 }) });
  }
  function _condText(c) {
    if (c.op === "quiet") return _quietText(c.value);
    var u = ovUnit(c.metric, ""), v = c.value + (u ? " " + u : "");
    return ovMetricLabel(c.metric) + " " + (_isChange(c.op)
      ? ieT(c.op === "drop" ? "iotExt.condDrop" : "iotExt.condRise", { v: v, w: _windowText(c.window_s) })
      : c.op + " " + v);
  }
  // The whole rule, with a sensor that several conditions share named once.
  function _ruleText(conds) {
    return conds.map(function (c, i) {
      return (i && conds[i - 1].sensor === c.sensor ? "" : c.sensor + " · ") + _condText(c);
    }).join(" + ");
  }
  // The sensor a ready-made rule starts with: one that has what it asks for,
  // the one outside, or `inside`, if its name or type tells. No metric: any.
  function _readySensor(sensors, metric, all, inside) {
    var best = "", top = -1;
    sensors.forEach(function (s) {
      var has = s.metrics || [];
      if ((metric && has.indexOf(metric) === -1) || s.enabled === false) return;
      var out = (/out|garden|yard|balcon|terrac|вън|двор|градин|балкон|терас/i.test(s.id + " " + (s.name || "")) ? 8 : 0) +
                (s.type === "remote" ? 4 : 0);
      var n = (inside ? 12 - out : out) +
              (!inside && all.every(function (m) { return has.indexOf(m) !== -1; }) ? 2 : 0) +
              (s.status === "ok" ? 1 : 0);
      if (n > top) { top = n; best = s.id; }
    });
    return best;
  }

  function alNewRule() { _ruleModalOpen(null); }

  // The editor for a new rule, or for `rule`.
  function _ruleModalOpen(rule) {
    var title = ieT(rule ? "iotExt.editRule" : "iotExt.newRule");
    if (!rule && _alertsData && (_alertsData.rules || []).length >= ALERT_MAX_RULES) {
      showToast(ieT("iotExt.ruleLimitReached"), ieT("iotExt.ruleLimitReachedMsg", { n: ALERT_MAX_RULES }), "warn");
      return;
    }
    _ruleModalClose();
    var ov = document.createElement("div");
    ov.className = "popup-overlay active";
    ov.id = "rule-modal";
    if (rule) ov.dataset.ruleId = rule.id;
    ov.innerHTML =
      '<div class="popup-content" style="width:min(520px,92vw)" role="dialog" aria-modal="true" aria-label="' + esc(title) + '">' +
        '<div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:14px">' +
          '<div style="font-weight:600;display:flex;align-items:center;gap:8px"><span data-icon="' + (rule ? "pencil" : "bell-plus") + '"></span> ' + esc(title) + '</div>' +
          '<button type="button" class="btn-mini" id="rule-cancel-x" aria-label="' + esc(ieT("common.close")) + '"><span data-icon="x"></span></button>' +
        '</div>' +
        '<div class="form-grid">' +
          (rule ? "" :
            '<div class="field" style="grid-column:1/-1"><label id="rule-ready-l">' + esc(ieT("iotExt.readyRules")) + '</label>' +
              '<div id="rule-ready" role="group" aria-labelledby="rule-ready-l">' + ALERT_READY.map(function (r, i) {
                return '<button type="button" class="btn" data-ready="' + i + '">' + esc(ieT("iotExt." + r.name)) + '</button>';
              }).join("") + '</div></div>') +
          '<div class="field" style="grid-column:1/-1"><label>' + esc(ieT("iotExt.ruleName")) + '</label><input class="input" id="rule-name" maxlength="32" placeholder="' + esc(ieT("iotExt.ruleNamePh")) + '"></div>' +
          '<div class="field" style="grid-column:1/-1"><label id="rule-conds-l">' + esc(ieT("iotExt.conditions")) + '</label>' +
            '<div id="rule-conds" role="group" aria-labelledby="rule-conds-l"></div>' +
            '<button type="button" class="btn" id="rule-add" style="align-self:flex-start"><span data-icon="plus"></span> ' + esc(ieT("iotExt.addCondition")) + '</button></div>' +
          '<div class="field"><label>' + esc(ieT("iotExt.sustainedFor")) + '</label><input class="input mono" id="rule-duration" type="number" min="0" step="1" value="0"><div class="hint">' + esc(ieT("iotExt.sustainedForHint")) + '</div></div>' +
          '<div class="field"><label>' + esc(ieT("iotExt.actions")) + '</label><div style="display:flex;gap:8px 14px;flex-wrap:wrap;align-items:center;min-height:34px">' +
            '<label class="check"><input type="checkbox" id="rule-act-toast" checked><span>' + esc(ieT("iotExt.actionToast")) + '</span></label>' +
            '<label class="check"><input type="checkbox" id="rule-act-mqtt"><span>MQTT</span></label>' +
            '<label class="check" title="' + esc(ieT("iotExt.actionKindleHint")) + '"><input type="checkbox" id="rule-act-kindle"><span>Kindle</span></label></div></div>' +
        '</div>' +
        '<div style="display:flex;justify-content:flex-end;gap:8px;margin-top:16px">' +
          '<button type="button" class="btn" id="rule-cancel">' + esc(ieT("common.cancel")) + '</button>' +
          '<button type="button" class="btn primary" id="rule-save"><span data-icon="check"></span> ' + esc(ieT(rule ? "common.save" : "iotExt.createRule")) + '</button>' +
        '</div>' +
      '</div>';
    document.body.appendChild(ov);
    reIcons(ov);
    _ruleKeys = _dialogKeys(ov, _ruleModalClose);
    _dialogBackdrop(ov, _ruleModalClose);
    document.getElementById("rule-cancel").addEventListener("click", _ruleModalClose);
    document.getElementById("rule-cancel-x").addEventListener("click", _ruleModalClose);

    var list = document.getElementById("rule-conds");
    var addBtn = document.getElementById("rule-add");
    var nameEl = document.getElementById("rule-name");
    var sensors = [], listState = "common.loading";

    function options(pairs, value) {
      return pairs.map(function (p) {
        return '<option value="' + esc(p[0]) + '"' + (p[0] === value ? " selected" : "") + '>' + esc(p[1]) + '</option>';
      }).join("");
    }
    // One condition's row. What it was opened with stays on offer: a sensor
    // that is gone, or a metric it has not reported since the restart.
    function addCond(c) {
      var row = document.createElement("div");
      row.className = "rule-cond";
      var sel = function (cls, label) { return '<select class="input ' + cls + '" aria-label="' + esc(ieT(label)) + '"></select>'; };
      row.innerHTML = sel("rc-sensor", "iotExt.sensor") + sel("rc-metric", "iotExt.metric") +
        '<button type="button" class="btn-mini rc-del" title="' + esc(ieT("iotExt.removeCondition")) + '" aria-label="' + esc(ieT("iotExt.removeCondition")) + '"><span data-icon="x"></span></button>' +
        '<div class="rc-test">' + sel("rc-op", "iotExt.condition") +
          '<input class="input mono rc-value" type="number" step="any" placeholder="0.0" aria-label="' + esc(ieT("iotExt.thresholdValue")) + '">' +
          '<span class="rc-unit"></span>' +
          '<label class="rc-within"><span>' + esc(ieT("iotExt.within")) + '</span>' + sel("rc-window", "iotExt.within") + '</label></div>';
      var q = function (cls) { return row.querySelector("." + cls); };
      function show() {
        var quiet = q("rc-op").value === "quiet";
        row.classList.toggle("quiet", quiet);          // about the sensor, not one metric
        q("rc-within").hidden = !_isChange(q("rc-op").value);
        q("rc-unit").textContent = quiet ? ieT("iotExt.unitMin") : ovUnit(q("rc-metric").value, "");
      }
      function fillMetrics(keep) {
        var s = sensors.filter(function (x) { return x.id === q("rc-sensor").value; })[0];
        var ms = ((s && s.metrics) || []).slice();
        if (keep && ms.indexOf(keep) === -1) ms.unshift(keep);
        q("rc-metric").innerHTML = options(ms.length ? ms.map(function (m) { return [m, ovMetricLabel(m)]; })
                                                     : [["", ieT("iotExt.metricPlaceholder")]], keep);
        show();
      }
      row._fill = function () {
        var pairs = sensors.map(function (s) { return [s.id, s.name || s.id]; });
        if (c.sensor && !sensors.some(function (s) { return s.id === c.sensor; })) pairs.push([c.sensor, c.sensor]);
        q("rc-sensor").innerHTML = options([["", ieT(listState)]].concat(pairs), c.sensor);
        fillMetrics(c.metric);
      };
      q("rc-op").innerHTML = options(Object.keys(ALERT_OPS).map(function (o) { return [o, ieT("iotExt." + ALERT_OPS[o])]; }), c.op || ">");
      var win = c.window_s || 10800;
      q("rc-window").innerHTML = options((ALERT_WINDOWS.indexOf(win) === -1 ? [win].concat(ALERT_WINDOWS) : ALERT_WINDOWS)
        .map(function (s) { return [String(s), _windowText(s)]; }), String(win));
      if (c.value !== undefined) q("rc-value").value = c.value;
      list.appendChild(row);
      row._fill();
      reIcons(row);
      q("rc-sensor").addEventListener("change", function () { fillMetrics(); });
      q("rc-metric").addEventListener("change", show);
      q("rc-op").addEventListener("change", show);
      q("rc-del").addEventListener("click", function () { ov._touched = true; row.remove(); count(); addBtn.focus(); });
      count();
    }
    function count() {
      list.classList.toggle("one", list.children.length === 1);   // the last one has no bin
      addBtn.hidden = list.children.length >= ALERT_MAX_CONDS;
    }
    addBtn.addEventListener("click", function () {
      ov._touched = true;
      // The next one is most often about the same sensor.
      var last = list.lastElementChild.querySelector(".rc-sensor").value;
      addCond({ sensor: last });
      list.lastElementChild.querySelector(".rc-metric").focus();
    });

    if (rule) {
      nameEl.value = rule.name || "";
      document.getElementById("rule-duration").value = (rule.expr && rule.expr.duration_s) || 0;
      document.getElementById("rule-act-toast").checked = (rule.actions || []).indexOf("toast") !== -1;
      document.getElementById("rule-act-mqtt").checked = (rule.actions || []).indexOf("mqtt") !== -1;
      document.getElementById("rule-act-kindle").checked = (rule.actions || []).indexOf("kindle") !== -1;
    }
    (rule && rule.expr ? _ruleConds(rule) : [{}]).forEach(addCond);

    // Off until the sensor list is in: before that a rule has no sensor yet.
    var saveBtn = document.getElementById("rule-save");
    var waiting = [saveBtn, addBtn].concat(Array.from(ov.querySelectorAll("[data-ready]")));
    waiting.forEach(function (b) { b.disabled = true; });
    ov.querySelectorAll("[data-ready]").forEach(function (b) {
      b.addEventListener("click", function () {
        var ready = ALERT_READY[+b.dataset.ready];
        ov._touched = true;
        var all = ready.conds.map(function (c) { return c.metric; });
        list.innerHTML = "";
        ready.conds.forEach(function (c) {
          addCond(Object.assign({ sensor: _readySensor(sensors, c.metric, all, c.inside) }, c));
        });
        nameEl.value = ieT("iotExt." + ready.name);
        document.getElementById("rule-duration").value = ready.duration_s || 0;
        document.getElementById("rule-act-kindle").checked = true;
      });
    });
    nameEl.focus();
    getSensors().then(function (d) {
      sensors = (d && d.sensors) || [];
      listState = "iotExt.sensorPlaceholder";
    }).catch(function () {
      listState = "iotExt.sensorsFailedToLoad";
    }).then(function () {
      Array.from(list.children).forEach(function (row) { row._fill(); });
      waiting.forEach(function (b) { b.disabled = false; });
    });

    saveBtn.addEventListener("click", _ruleModalSave);
  }

  function _ruleModalSave() {
    var list    = document.getElementById("rule-conds");
    var durEl   = document.getElementById("rule-duration");
    var toastEl = document.getElementById("rule-act-toast");
    var mqttEl  = document.getElementById("rule-act-mqtt");
    var name    = document.getElementById("rule-name").value.trim();
    // min="0" on the input doesn't stop typed negatives (no native form
    // submit) — clamp so duration_s never goes negative into the uint32.
    var dur     = Math.max(0, parseInt(durEl.value || "0", 10) || 0);
    var wrong   = "";
    var conds = Array.from(list.children).map(function (row) {
      var get = function (cls) { return row.querySelector("." + cls).value; };
      var c = { sensor: get("rc-sensor"), metric: get("rc-metric"), op: get("rc-op"), value: +get("rc-value") };
      if (_isChange(c.op)) c.window_s = +get("rc-window");
      if (c.op === "quiet") c.metric = "";
      if (!wrong) {
        wrong = !c.sensor ? (c.op === "quiet" ? "iotExt.pickSensor" : "iotExt.pickSensorAndMetric")
              : !c.metric && c.op !== "quiet" ? "iotExt.pickSensorAndMetric"
              : get("rc-value") === "" || isNaN(c.value) ? "iotExt.enterNumericThreshold"
              : _isChange(c.op) && c.value <= 0 ? "iotExt.changeAboveZero"
              : c.op === "quiet" && c.value < 1 ? "iotExt.quietAboveZero" : "";
      }
      return c;
    });
    if (wrong) { showToast(ieT("iotExt.missingField"), ieT(wrong), "warn"); return; }
    var actions = [];
    if (toastEl.checked) actions.push("toast");
    if (mqttEl.checked) actions.push("mqtt");
    if (document.getElementById("rule-act-kindle").checked) actions.push("kindle");
    if (!actions.length) actions = ["toast"];   // matches the firmware default

    var ov = document.getElementById("rule-modal");
    var editId = ov && ov.dataset.ruleId;
    var fields = {
      name: _utf8Clip(name || _ruleText(conds), RULE_NAME_BYTES),
      expr: Object.assign({}, conds[0], { duration_s: dur }),
      and: conds.slice(1),
      actions: actions,
    };

    var btn = document.getElementById("rule-save");
    if (btn) btn.disabled = true;

    _editRules(function (rules) {
      if (editId) {
        var r = _ruleById(rules, editId);
        if (!r) throw new Error(ieT("iotExt.ruleGone"));
        r.name = fields.name; r.expr = fields.expr; r.and = fields.and; r.actions = fields.actions;
        return;
      }
      if (rules.length >= ALERT_MAX_RULES) throw new Error(ieT("iotExt.ruleLimitReachedShort", { n: ALERT_MAX_RULES }));
      // id must fit the firmware's 23 bytes: short slug + base36 suffix
      var slug = (name || conds[0].metric || conds[0].op).toLowerCase().replace(/[^a-z0-9]+/g, "").slice(0, 9);
      rules.push({
        id: (slug || "rule") + "_" + Date.now().toString(36).slice(-5),
        name: fields.name, enabled: true, snooze_until: 0,
        expr: fields.expr, and: fields.and, actions: fields.actions,
      });
    })
      .then(function () {
        _ruleModalClose();
        showToast(ieT(editId ? "iotExt.ruleSaved" : "iotExt.ruleCreated"), fields.name, "ok");
      })
      .catch(function (e) {
        if (btn) btn.disabled = false;
        _ruleSaveFailed(e);
      });
  }

  // Cut to what the firmware's field holds, whole characters only: it cuts by
  // bytes, and a Cyrillic letter takes two.
  var RULE_NAME_BYTES = 47;
  function _utf8Clip(str, max) {
    var out = "", n = 0;
    Array.from(str).forEach(function (ch) {
      n += unescape(encodeURIComponent(ch)).length;
      if (n <= max) out += ch;
    });
    return out;
  }

  // ── Changing rules ─────────────────────────────────────────────────────────
  function _ruleById(rules, id) {
    return rules.filter(function (r) { return r && r.id === id; })[0] || null;
  }

  function _ruleSaveFailed(e) {
    showToast(ieT("iotExt.saveFailed"), (e && e.message) || ieT("iotExt.couldNotReachDevice"), "err");
  }

  // The firmware replaces the whole rule list with what is posted, so every
  // change starts from the list as the device holds it now, never from what
  // this tab read a while ago (another tab or phone may have added a rule).
  // `change` edits the array in place, or throws to call the save off. What
  // the page shows follows only once the device has said yes.
  function _editRules(change) {
    return _fetchAlerts().then(function (data) {
      var rules = JSON.parse(JSON.stringify(data.rules || []));
      change(rules);
      var body = rules.map(function (r) {      // settings only, not the live state
        return { id: r.id, name: r.name, enabled: !!r.enabled, snooze_until: r.snooze_until || 0,
                 expr: r.expr, and: r.and && r.and.length ? r.and : undefined, actions: r.actions };
      });
      return postWithCsrf("/api/alerts", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ rules: body }),
      }, 30000).then(writeAnswer).then(function () {
        _alertsShow({ rules: rules, history: data.history || [] });
      });
    });
  }

  function alEditRule(id) {
    var rule = _alertsData && _ruleById(_alertsData.rules || [], id);
    if (rule) _ruleModalOpen(rule);
  }

  function alDeleteRule(id) {
    var rule = _alertsData && _ruleById(_alertsData.rules || [], id);
    if (!rule || !confirm(ieT("iotExt.confirmDeleteRule", { name: rule.name || rule.id }))) return;
    _editRules(function (rules) {
      for (var i = rules.length; i--; ) if (rules[i].id === id) rules.splice(i, 1);
    })
      .then(function () { showToast(ieT("iotExt.ruleDeleted"), rule.name || rule.id, "ok"); })
      .catch(_ruleSaveFailed);
  }

  // Quiet for `hours`; 0 ends a snooze.
  function _snoozeRule(id, hours) {
    var until = hours > 0 ? Math.floor(Date.now() / 1000) + hours * 3600 : 0;
    return postWithCsrf("/api/alerts/snooze", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ rule_id: id, until_ts: until }),
    }, 15000).then(writeAnswer).then(function () {
      var rule = _alertsData && _ruleById(_alertsData.rules || [], id);
      if (rule) { rule.snooze_until = until; rule.firing = false; }
      if (_alertsData) _alertsShow(_alertsData);
      showToast(until ? ieT("iotExt.snoozedUntil", { t: _clock(until) }) : ieT("iotExt.snoozeEnded"),
                (rule && rule.name) || id, "ok");
    }).catch(_ruleSaveFailed);
  }
  function alWakeRule(id) { _snoozeRule(id, 0); }

  function _clock(ts) {
    var d = new Date(ts * 1000), two = function (n) { return (n < 10 ? "0" : "") + n; };
    var t = two(d.getHours()) + ":" + two(d.getMinutes());
    return d.toDateString() === new Date().toDateString() ? t : two(d.getDate()) + "." + two(d.getMonth() + 1) + " " + t;
  }

  // The date and time of a past alert, today's too: "26.12 10:14", and with the
  // year when it is not this one.
  function _stamp(ts) {
    if (!ts) return "";
    var d = new Date(ts * 1000), two = function (n) { return (n < 10 ? "0" : "") + n; };
    return two(d.getDate()) + "." + two(d.getMonth() + 1) +
      (d.getFullYear() !== new Date().getFullYear() ? "." + d.getFullYear() : "") +
      " " + two(d.getHours()) + ":" + two(d.getMinutes());
  }

  // ── Alerts in the browser ──────────────────────────────────────────────────
  // A rule with the browser action leaves a notice on the device, which hands
  // each one out once (GET /api/alerts/toasts). Asked for while a page is in
  // view and only if some rule has that action: with no such rule nothing is
  // sent to the device.
  var ALERT_POLL_MS = 30000;
  var _alertPollTimer = null;
  function _alertPollStart() {
    if (!_alertPollTimer) _alertPollTimer = setInterval(_alertPoll, ALERT_POLL_MS);
  }
  function _alertPoll() {
    if (document.hidden || root.dataset.mode === "legacy") return;
    // The first read failed (a busy device answers 503): ask again, or the
    // bell and the notices would stay off until the page is reloaded.
    if (!_alertsData) { _loadAlertsData(true); return; }
    var live = (_alertsData.rules || []).filter(function (r) { return r && r.enabled; });
    var wants = live.some(function (r) { return (r.actions || []).indexOf("toast") !== -1; });
    var old = Date.now() - _alertsAt > 2 * ALERT_POLL_MS - 1000;
    var shown = typeof currentPage !== "undefined" && currentPage === "alerts";
    var firing = live.some(function (r) { return r.firing; });
    (wants ? fetchWithTimeout("/api/alerts/toasts", {}, 10000)
               .then(function (r) { return r.ok ? r.json() : []; })
           : Promise.resolve([]))
      .then(function (list) {
        list = Array.isArray(list) ? list : [];
        // What piled up while no page was open: the newest three, and a count.
        var newest = list.slice(-3);
        if (list.length > newest.length) {
          showToast(ieT("iotExt.moreAlerts", { n: list.length - newest.length }), ieT("iotExt.moreAlertsHint"), "warn");
        }
        newest.forEach(function (a) {
          showToast(a.name || a.rule_id, _alertValueText(a) + " · " + _relTime(a.ts), "warn");
        });
        // The page and the badges follow: at once after an alert, and once a
        // minute while there is a state on show that may have ended.
        if (list.length || (old && (shown || firing))) return _loadAlertsData(true);
      })
      .catch(function () {});
  }

  // What a notice or a line of the history measured: "31.2 °C", and for several
  // conditions or a change "Pressure −4.2 hPa in 3 h, Humidity 82 %". A rule
  // that is gone, or has other conditions by now, leaves the bare number.
  function _alertValueText(a) {
    if (a.value === undefined || a.value === null) return "";
    var conds = _ruleConds(_alertsData && _ruleById(_alertsData.rules || [], a.rule_id));
    var vals = a.values || [a.value];
    if (a.changed || conds.length !== vals.length) return String(Math.round(a.value * 100) / 100);
    var plain = conds.length === 1 && !_isChange(conds[0].op);
    return conds.map(function (c, i) {
      if (c.op === "quiet") return _quietText(vals[i]);
      // A change keeps its tenths: a storm is a fall of 3.6 hPa, not of 4.
      var u = ovUnit(c.metric, "");
      var t = (_isChange(c.op) ? Math.round(vals[i] * 10) / 10 : ovFmtValue(c.metric, vals[i])) + (u ? " " + u : "");
      if (plain) return t;
      if (_isChange(c.op)) t = ieT("iotExt.movedIn", { v: (c.op === "drop" ? "−" : "+") + t, w: _windowText(c.window_s) });
      return ovMetricLabel(c.metric) + " " + t;
    }).join(", ");
  }

  // A rule by name, for the history; one deleted since is left with its id.
  function _ruleName(id) {
    var rule = _alertsData && _ruleById(_alertsData.rules || [], id);
    return (rule && rule.name) || id || "";
  }
  // One line of the history, on the Alerts page and in the Overview's feed.
  function _alertFeedRow(h) {
    if (!h) return "";
    return '<div class="alert-feed-row">' +
      '<span class="af-time"><span class="af-at">' + esc(_stamp(h.ts)) + '</span> ' + esc(_relTime(h.ts)) + '</span>' +
      '<div><div class="af-name">' + esc(_ruleName(h.rule_id)) + '</div>' +
        '<div class="af-val">' + esc(_alertValueText(h)) + '</div></div>' +
      '<span class="badge ' + (h.outcome === "fired" ? "err" : "dim") + '">' + esc(_outcomeText(h.outcome)) + '</span>' +
    '</div>';
  }

  // An alert history entry's outcome ("fired") in the page's language; the
  // badge draws it in capitals.
  function _outcomeText(o) {
    o = o || "ok";
    var k = "iotExt.outcome_" + o, t = ieT(k);
    return t !== k ? t : o;
  }

  // Format a unix timestamp as a relative time string ("3 min ago", "2 h ago").
  function _relTime(ts) {
    if (!ts) return "—";
    var diff = Math.floor(Date.now() / 1000) - ts;
    if (diff < 0)    return ieT("iotExt.justNow");
    if (diff < 60)   return ieT("iotExt.secondsAgo", { n: diff });
    if (diff < 3600) return ieT("iotExt.minutesAgo", { n: Math.floor(diff / 60) });
    if (diff < 86400) return ieT("iotExt.hoursAgo", { n: Math.floor(diff / 3600) });
    return ieT("iotExt.daysAgo", { n: Math.floor(diff / 86400) });
  }

  // ── Sensor diagnostics (formerly the Health page) ──────────────────────────
  // The standalone /health page was removed; the same content is now offered
  // as a deck card type (id "diagnostics") on the Overview page.  Logic for
  // fetching, rendering, and summarising lives here so the card can call it.
  var _overviewHealthData = null;

  function populateDiagnostics() {
    getSensors()
      .then(function (data) {
        var sensors = (data && data.sensors) || [];
        _overviewHealthData = sensors;
        renderHealthGrid(sensors);
      })
      .catch(function () {
        var grid = document.getElementById("health-grid");
        if (grid) {
          grid.innerHTML = "";
          grid.appendChild(emptyState({ icon: "heart-pulse", title: ieT("iotExt.unableToLoad"), msg: ieT("iotExt.couldNotReachSensors") }));
        }
      });
  }

  // One segment per hour, oldest first, from the firmware's hourly buckets
  // (ok / warn / err / unknown). Older firmware sends no buckets: then the
  // bar is estimated from the 24 h uptime percentage as before.
  // Each segment's tooltip names the hour (counted back from now: the
  // firmware's slots run from its first read, not from the clock) and what
  // happened in it.
  var BUCKET_WORD = { ok: "iotExt.hourOk", warn: "iotExt.hourWarn", err: "iotExt.hourErr", unknown: "iotExt.hourUnknown" };
  function uptimeBar(uptime, state, buckets) {
    if (state !== "disabled" && Array.isArray(buckets) && buckets.length) {
      var last = buckets.length - 1;
      return buckets.map(function (b, i) {
        var c = (b === "ok" || b === "warn" || b === "err") ? b : "unknown";
        var ago = last - i;
        var when = ago === 0 ? ieT("iotExt.hourNow") : ieT("iotExt.hourAgo", { a: ago, b: ago + 1 });
        return "<span class='" + c + "' title='" + esc(when + " · " + ieT(BUCKET_WORD[c])) + "'></span>";
      }).join("");
    }
    var slots = 24;
    var html = "";
    for (var i = 0; i < slots; i++) {
      var threshold = slots * (1 - uptime / 100);
      var cls = state === "err" ? "err"
              : state === "disabled" ? "unknown"
              : state === "warn" && i >= slots - Math.ceil(threshold) ? "warn"
              : i < threshold ? "err"
              : "ok";
      html += "<span class='" + cls + "'></span>";
    }
    return html;
  }

  function renderHealthGrid(sensors) {
    var grid = document.getElementById("health-grid");
    if (!grid) return;
    if (!sensors.length) {
      grid.innerHTML = "";
      grid.appendChild(emptyState({ icon: "heart-pulse", title: ieT("iotExt.noSensors"), msg: ieT("iotExt.addSensorsViaCoreLogic") }));
      return;
    }

    var upCount = 0, staleCount = 0, errCount = 0, totalRetries = 0;
    var staleNames = [], errNames = [];

    grid.innerHTML = sensors.map(function (s) {
      if (!s) return "";
      // /api/sensors nests health metrics inside s.health.*  with different
      // field names than the legacy flat layout the renderer originally expected.
      var h = s.health || {};
      // Firmware reports a failing sensor as status:"error" (SensorManager::toJson);
      // accept "err" too for forward-compat. Otherwise errored sensors render "ok".
      var state = (s.status === "err" || s.status === "error") ? "err"
                : s.status === "stale"  ? "warn"
                : s.enabled === false   ? "disabled"
                : "ok";
      var uptime  = h.uptime_pct_24h  !== undefined ? h.uptime_pct_24h
                  : (state === "err" ? 0 : state === "warn" ? 80 : 99);
      // The percentage covers only the hours with data: after a restart that
      // is the last hour or two, so say which period it is.
      var buckets = Array.isArray(h.uptime_buckets_24h) && h.uptime_buckets_24h.length
                  ? h.uptime_buckets_24h : null;
      var known   = buckets ? buckets.filter(function (b) { return b !== "unknown"; }).length : 24;
      var pct     = uptime.toFixed(1);
      var uptimeLabel = known === 0 ? ieT("iotExt.uptimeNoData")
                      : known >= 24 ? ieT("iotExt.uptime24h", { pct: pct })
                      : ieT("iotExt.uptimeHours", { n: known, pct: pct });
      var reads   = h.reads_24h   || 0;
      var errors  = h.errors_24h  || 0;
      // API has no explicit retry counter; surface error_count instead (failed
      // reads since the last good one; a good read clears it).
      var retries = s.error_count  || 0;
      // avg_latency_us is in microseconds — convert to ms for display.
      var avgLat  = h.avg_latency_us !== undefined
                  ? (h.avg_latency_us / 1000).toFixed(2) + " ms" : "—";
      var lastSeen = h.last_read_ms_ago !== undefined
                  ? ieT("iotExt.secondsAgo", { n: Math.round(h.last_read_ms_ago / 1000) }) : "—";

      if (state === "ok")   upCount++;
      if (state === "warn") { staleCount++; staleNames.push(s.id); }
      if (state === "err")  { errCount++;   errNames.push(s.id); }
      totalRetries += retries;

      return '<div class="health-tile' + (state === "err" ? " err" : state === "warn" ? " warn" : "") + '">' +
        '<div class="health-tile-head">' +
          '<div class="health-name" title="' + esc(s.type || "") + '"><span data-icon="cpu"></span>' + esc(s.id || s.type) + '</div>' +
          '<span class="badge ' + (state === "ok" ? "ok" : state === "err" ? "err" : state === "warn" ? "warn" : "dim") + '">' + state.toUpperCase() + '</span>' +
        '</div>' +
        '<div style="font-size:11px;color:var(--text-3)">' + esc(s.name || s.type || "") + (s.interface ? ' · ' + esc(s.interface) : '') + '</div>' +
        '<div>' +
          '<div class="mono" style="font-size:11px;color:var(--text-3);margin-bottom:4px">' + esc(uptimeLabel) + '</div>' +
          '<div class="health-uptime-bar" aria-label="' + esc(uptimeLabel) + '">' + uptimeBar(uptime, state, buckets) + '</div>' +
          (buckets ? '<div class="health-uptime-axis"><span>' + esc(ieT("iotExt.axisStart")) + '</span><span>' + esc(ieT("iotExt.axisNow")) + '</span></div>' : '') +
        '</div>' +
        '<div class="health-stats">' +
          '<div class="health-stat"><span class="health-stat-l" title="' + esc(ieT("iotExt.reads")) + '">' + esc(ieT("iotExt.reads")) + '</span><span class="health-stat-v">' + reads.toLocaleString() + '</span></div>' +
          '<div class="health-stat"><span class="health-stat-l" title="' + esc(ieT("iotExt.errors")) + '">' + esc(ieT("iotExt.errors")) + '</span><span class="health-stat-v' + (state === "err" && errors > 0 ? " err" : "") + '">' + errors + '</span></div>' +
          '<div class="health-stat"><span class="health-stat-l" title="' + esc(ieT("iotExt.retriesHint")) + '">' + esc(ieT("iotExt.retries")) + '</span><span class="health-stat-v' + (retries > 0 ? " err" : "") + '">' + retries + '</span></div>' +
          '<div class="health-stat"><span class="health-stat-l" title="' + esc(ieT("iotExt.avgLatency")) + '">' + esc(ieT("iotExt.avgLatency")) + '</span><span class="health-stat-v">' + avgLat + '</span></div>' +
        '</div>' +
        '<div style="display:flex;justify-content:space-between;font-size:11px;color:var(--text-3);font-family:var(--mono)">' +
          '<span>' + esc(ieT("iotExt.lastLabel")) + ' ' + esc(lastSeen) + '</span>' +
        '</div>' +
      '</div>';
    }).join("");

    reIcons(grid);
    setEl("hl-summary", ieT("iotExt.healthSummary", {
      total: sensors.length, up: upCount, stale: staleCount, err: errCount,
    }));
  }

  // ─── Sensors page: live-cycle section (merged from removed Live page) ────
  // The standalone Live page was removed; its current-cycle + state-machine
  // cards now mount at the top of the Sensors page in legacy / hybrid modes
  // (i.e. whenever a flow-meter is wired).  In continuous mode the section
  // is skipped — there's nothing to display.
  function injectSensorsLiveCycle(mode) {
    if (mode === "continuous") return;
    var sensorsPage = document.getElementById("page-sensors");
    if (!sensorsPage) return;
    if (document.getElementById("sensors-live-cycle")) return;

    var section = document.createElement("section");
    section.id = "sensors-live-cycle";
    section.className = "sensors-live-cycle";
    section.style.marginBottom = "var(--gap)";
    // Use `slc-` (sensors-live-cycle) prefix on every ID so the injected
    // Sensors card doesn't collide with the matching nodes in #page-live
    // (which carry the same semantic IDs `live-liters`, `live-pulses`, …).
    // getElementById returns first-match in document order, and the legacy
    // Live section parses before this card injects — without unique IDs
    // the Sensors mirror would stay stale while the hidden Live page nodes
    // got the updates (codex review PR #108).
    section.innerHTML =
      '<div class="grid grid-12">' +
        '<div class="card span-8">' +
          '<div class="card-head">' +
            '<div class="card-title"><span data-icon="droplets"></span> ' + esc(ieT("iotExt.currentCycle")) + '</div>' +
            '<span class="badge dim mono" id="slc-state">IDLE</span>' +
          '</div>' +
          '<div class="card-body">' +
            '<div style="display:flex;align-items:center;gap:24px;flex-wrap:wrap;justify-content:space-between">' +
              '<div class="bigstat"><div class="bigstat-l">' + esc(ieT("iotExt.volume")) + '</div><div class="bigstat-v mono"><span id="slc-liters">0.00</span><span>L</span></div></div>' +
              '<div class="bigstat"><div class="bigstat-l">' + esc(ieT("iotExt.pulses")) + '</div><div class="bigstat-v mono" id="slc-pulses">0</div></div>' +
              '<div class="bigstat"><div class="bigstat-l">' + esc(ieT("iotExt.duration")) + '</div><div class="bigstat-v mono"><span id="slc-cycleTime">0</span><span>s</span></div></div>' +
              '<div class="bigstat"><div class="bigstat-l">' + esc(ieT("iotExt.trigger")) + '</div><div class="bigstat-v" style="color:var(--accent)" id="slc-trigger">–</div></div>' +
            '</div>' +
          '</div>' +
        '</div>' +
        '<div class="card span-4">' +
          '<div class="card-head"><div class="card-title"><span data-icon="git-branch"></span> ' + esc(ieT("iotExt.stateMachine")) + '</div></div>' +
          '<div class="card-body" style="display:flex;flex-direction:column;gap:12px">' +
            '<div id="sensors-live-state-wrap">' +
              '<div id="slc-state-mirror" class="badge dim">–</div>' +
              '<div class="mono" style="font-size:11px;color:var(--text-3);margin-top:8px">' + ieT("iotExt.liveCycleHint") + '</div>' +
            '</div>' +
          '</div>' +
        '</div>' +
      '</div>';

    // Mount it as the first child of the Sensors page, after .page-head.
    var head = sensorsPage.querySelector(".page-head");
    if (head && head.nextSibling) sensorsPage.insertBefore(section, head.nextSibling);
    else sensorsPage.appendChild(section);
    reIcons(section);

    // Hook the existing /api/live stream so values update.  We piggy-back on
    // the same SSE that the Live page uses (core.js sets up liveES); if it's
    // not active we fall back to a 2 s poll of /api/status.
    _wireLiveCycleMirror();
  }

  // SSE-first: the firmware pushes a `live` event on /api/events at 1 Hz with
  // the full snapshot (pulses, liters, cycleTime, trigger, state, …).  Falls
  // back to /api/live polling when EventSource is unavailable or fails.
  // Sleeps entirely when the Sensors page isn't visible (document.hidden or
  // the page is not .active) to save CPU + bandwidth on the AP.
  var _liveCycleES    = null;
  var _liveCycleTimer = null;

  function _liveCycleApply(d) {
    if (!d) return;
    setEl("slc-liters",    typeof d.liters   === "number" ? d.liters.toFixed(2) : "0.00");
    setEl("slc-pulses",    d.pulses    !== undefined ? d.pulses    : 0);
    setEl("slc-cycleTime", d.cycleTime !== undefined ? d.cycleTime : 0);
    setEl("slc-trigger",   d.trigger   || "–");
    if (d.state) {
      var s = String(d.state).toUpperCase();
      setEl("slc-state",        s);
      setEl("slc-state-mirror", s);
    }
  }

  function _liveCyclePageVisible() {
    if (document.hidden) return false;
    var sensorsPage = document.getElementById("page-sensors");
    return sensorsPage && sensorsPage.classList.contains("active");
  }

  function _liveCycleStop() {
    if (_liveCycleES)    { try { _liveCycleES.close(); } catch (e) {} _liveCycleES = null; }
    if (_liveCycleTimer) { clearInterval(_liveCycleTimer); _liveCycleTimer = null; }
  }

  function _liveCycleStart() {
    if (!document.getElementById("sensors-live-cycle")) return;
    if (_liveCycleES || _liveCycleTimer) return; // already running

    // Prefer SSE — single TCP connection, 1 Hz push.  Track a small error
    // counter: if the browser fails to reconnect 3 times in a row (server
    // 404, CSP block, captive-portal redirect, …) we close SSE and degrade
    // to polling so the card doesn't sit frozen (gemini review PR #108).
    if (typeof EventSource !== "undefined") {
      try {
        _liveCycleES = new EventSource("/api/events");
        var errCount = 0;
        _liveCycleES.addEventListener("live", function (ev) {
          errCount = 0;
          try { _liveCycleApply(JSON.parse(ev.data)); } catch (e) {}
        });
        _liveCycleES.onerror = function () {
          errCount++;
          if (errCount < 3) return;  // let the browser keep auto-retrying
          try { _liveCycleES.close(); } catch (e) {}
          _liveCycleES = null;
          _startLiveCyclePolling();
        };
      } catch (e) { _liveCycleES = null; }
    }
    // Polling fallback — used when SSE is unavailable up-front and when
    // SSE persistently errors (see onerror handler above).  4 s instead of
    // the old 2 s; paired with SSE on fresh devices it's a safety net,
    // not the primary transport.
    if (!_liveCycleES) _startLiveCyclePolling();
  }

  function _startLiveCyclePolling() {
    if (_liveCycleTimer) return;
    _liveCycleTimer = setInterval(function () {
      if (!_liveCyclePageVisible()) return;
      fetchWithTimeout("/api/live", {}, 8000)
        .then(function (r) { return r.ok ? r.json() : null; })
        .then(_liveCycleApply)
        .catch(function () {});
    }, 4000);
  }

  function _wireLiveCycleMirror() {
    _liveCycleStart();
    // Pause / resume on tab visibility — keeps an idle laptop or backgrounded
    // phone from streaming when nothing is watching.
    document.addEventListener("visibilitychange", function () {
      if (document.hidden) _liveCycleStop();
      else if (_liveCyclePageVisible()) _liveCycleStart();
    });
    // Also re-evaluate when the SPA swaps pages — cheap MutationObserver.
    var main = document.getElementById("main-content") || document.querySelector(".main");
    if (main) {
      var mo = new MutationObserver(function () {
        if (_liveCyclePageVisible()) _liveCycleStart();
        else _liveCycleStop();
      });
      mo.observe(main, { attributes: true, subtree: true, attributeFilter: ["class"] });
    }
  }

  // ─── Compare-mode chips in sensor chart card ──────────────────────────────
  function injectCompareChips() {
    // Find the sensor chart card in page-sensors (class card after the grid)
    var sensorsPage = document.getElementById("page-sensors");
    if (!sensorsPage) return;

    // Look for the card that contains the sensor chart
    var chartCard = sensorsPage.querySelector(".card:last-of-type");
    if (!chartCard || chartCard.querySelector(".compare-chips")) return;

    // Replace the old two-selector overlay row with chip-based compare
    var oldOverlay = chartCard.querySelector('div[style*="border-top"]');
    if (oldOverlay) oldOverlay.remove();

    var chipBar = document.createElement("div");
    chipBar.className = "compare-chips";
    chipBar.innerHTML =
      '<span style="color:var(--text-3);align-self:center;margin-right:4px;font-size:11px">' + esc(ieT("iotExt.compareLabel")) + '</span>' +
      '<button class="cmp-add"><span data-icon="plus"></span> ' + esc(ieT("iotExt.addSeries")) + '</button>';

    // Insert after card-head
    var cardHead = chartCard.querySelector(".card-head");
    if (cardHead) cardHead.insertAdjacentElement("afterend", chipBar);

    reIcons(chipBar);

    // Add series button → show a simple dropdown from current sensor selects
    chipBar.querySelector(".cmp-add").addEventListener("click", function () {
      var s1 = document.getElementById("sc-sensor");
      var m1 = document.getElementById("sc-metric");
      if (!s1 || !s1.value || !m1 || !m1.value) {
        showToast(ieT("iotExt.selectSensorFirst"), ieT("iotExt.selectSensorFirstMsg"), "warn");
        return;
      }
      var existing = chipBar.querySelectorAll(".cmp-chip");
      var colors = ["var(--warn)", "var(--ok)", "var(--err)", "var(--accent-2)"];
      var color = colors[existing.length % colors.length];

      var chip = document.createElement("span");
      chip.className = "cmp-chip";
      chip.innerHTML =
        '<span class="cmp-dot" style="background:' + color + '"></span>' +
        esc(s1.options[s1.selectedIndex].text) + " · " + esc(m1.value) + " " +
        '<button class="cmp-chip-rm" aria-label="' + esc(ieT("iotExt.removeSeries")) + '">×</button>';
      chip.querySelector(".cmp-chip-rm").addEventListener("click", function () {
        chip.remove();
      });
      chipBar.insertBefore(chip, chipBar.querySelector(".cmp-add"));
    });
  }

  // ─── 4-step Add Sensor wizard ─────────────────────────────────────────────
  var _wizardEl = null;
  var _wizStep = 1;
  var _wizKeys = null;   // lets go of the keyboard (_dialogKeys)
  var _wizLabelKeys = ["iotExt.wizStepType", "iotExt.wizStepIdZone", "iotExt.wizStepInterface", "iotExt.wizStepReview"];

  function buildWizardModal() {
    if (document.getElementById("sensorWizard")) return;

    var wiz = document.createElement("div");
    wiz.className = "modal-backdrop";
    wiz.id = "sensorWizard";
    wiz.setAttribute("role", "dialog");
    wiz.setAttribute("aria-modal", "true");
    wiz.setAttribute("aria-label", ieT("iotExt.addSensor"));

    var typeCards = [
      ["bme280",  "thermometer",     "BME280",    "I2C · T/H/P"],
      ["bme688",  "thermometer-sun", "BME688",    "I2C · T/H/P/gas/IAQ"],
      ["bme680",  "thermometer-sun", "BME680",    "I2C · T/H/P/gas/IAQ"],
      ["sds011",  "cloud-fog",       "SDS011",    "UART · PM2.5/10"],
      ["pms5003", "cloud-fog",       "PMS5003",   "UART · PM1/2.5/10"],
      ["sps30",   "cloud-fog",       "SPS30",     "I2C · PM1/2.5/4/10"],
      ["sgp30",   "wind",            "SGP30",     "I2C · TVOC/eCO₂"],
      ["ens160",  "wind",            "ENS160",    "I2C · AQI/TVOC"],
      ["scd4x",   "leaf",            "SCD4x",     "I2C · CO₂"],
      ["bh1750",  "sun",             "BH1750",    "I2C · Lux"],
      ["ds18b20", "thermometer",     "DS18B20",   "1-Wire · Temp"],
      ["yfs201",  "droplets",        "YF-S201",   "Pulse · Flow"],
      ["rain",    "cloud-rain",      "Rain",      "Pulse"],
      ["wind",    "wind",            "Wind",      "Pulse"],
      ["remote",  "cpu",             "Remote",    "HTTP \u00b7 satellite node"],
    ];

    var typeGridHTML = typeCards.map(function (c) {
      return '<button type="button" class="wiz-type-card" aria-pressed="false" data-type="' + c[0] + '">' +
        '<span data-icon="' + c[1] + '"></span>' +
        '<span class="wiz-type-name">' + esc(c[2]) + '</span>' +
        '<span class="wiz-type-meta">' + esc(c[3]) + '</span>' +
      '</button>';
    }).join("");

    wiz.innerHTML =
      '<div class="modal">' +
        '<div class="modal-head">' +
          '<div class="modal-title"><span data-icon="plus-circle"></span> ' + esc(ieT("iotExt.addSensor")) + '</div>' +
          '<button class="btn-mini" id="wizClose" aria-label="' + esc(ieT("common.close")) + '"><span data-icon="x"></span></button>' +
        '</div>' +
        '<div class="modal-body">' +
          '<div class="wiz-steps">' +
            '<div class="wiz-dot active"></div><div class="wiz-dot"></div><div class="wiz-dot"></div><div class="wiz-dot"></div>' +
          '</div>' +
          // Step 1
          '<div class="wiz-step active" data-step="1">' +
            '<div class="label" style="margin-bottom:8px;font-size:12px;color:var(--text-3);font-weight:600">' + esc(ieT("iotExt.sensorTypeLabel")) + '</div>' +
            '<div class="wiz-type-grid">' + typeGridHTML + '</div>' +
          '</div>' +
          // Step 2
          '<div class="wiz-step" data-step="2">' +
            '<div class="form-grid">' +
              '<div class="field"><label for="wiz-id">' + esc(ieT("iotExt.sensorIdLabel")) + '</label><input id="wiz-id" class="input mono" value="new_sensor" placeholder="' + esc(ieT("iotExt.sensorIdPh")) + '"/><p class="hint">' + esc(ieT("iotExt.sensorIdHint")) + '</p></div>' +
              '<div class="field"><label for="wiz-zone">' + esc(ieT("iotExt.zoneLabel")) + '</label><select id="wiz-zone" class="input"><option>indoor</option><option>outdoor</option><option>utility</option></select></div>' +
              '<div class="field" style="grid-column:span 2"><label for="wiz-name">' + esc(ieT("iotExt.displayNameLabel")) + '</label><input id="wiz-name" class="input" value="' + esc(ieT("iotExt.newSensorDefault")) + '"/></div>' +
            '</div>' +
          '</div>' +
          // Step 3
          '<div class="wiz-step" data-step="3">' +
            '<div class="form-grid">' +
              '<div class="field"><label for="wiz-iface">' + esc(ieT("iotExt.interfaceLabel")) + '</label><select id="wiz-iface" class="input"><option>I2C</option><option>UART</option><option>Pulse</option><option>GPIO</option><option>ADC</option><option>1-Wire</option><option>HTTP</option></select></div>' +
              // I2C fields
              '<div class="field wiz-if" data-if="i2c"><label for="wiz-addr">' + esc(ieT("iotExt.i2cAddressLabel")) + '</label><input id="wiz-addr" class="input mono" value="0x76"/></div>' +
              wizPinField("wiz-sda", ieT("iotExt.sdaPinLabel"), 6, "i2c") +
              wizPinField("wiz-scl", ieT("iotExt.sclPinLabel"), 7, "i2c") +
              // UART fields
              wizPinField("wiz-rx", ieT("iotExt.rxPinLabel"), 4, "uart") +
              wizPinField("wiz-tx", ieT("iotExt.txPinLabel") + " " + ieT("iotExt.optionalParen"), -1, "uart") +
              '<div class="field wiz-if" data-if="uart"><label for="wiz-baud">' + esc(ieT("iotExt.baudLabel")) + '</label><input id="wiz-baud" class="input mono" type="number" value="9600"/></div>' +
              // GPIO / ADC / 1-Wire: single data pin
              wizPinField("wiz-pin", ieT("iotExt.dataPinLabel"), 4, "pulse gpio adc 1-wire") +
              '<div class="field wiz-if" data-if="http"><label for="wiz-node">' + esc(ieT("iotExt.remoteNodeIdLabel")) + '</label><input id="wiz-node" class="input mono" type="text" placeholder="' + esc(ieT("iotExt.remoteNodeIdPh")) + '"/></div>' +
              // Always shown
              '<div class="field"><label for="wiz-int">' + esc(ieT("iotExt.readIntervalLabel")) + '</label><input id="wiz-int" class="input mono" type="number" value="10000" min="500"/></div>' +
            '</div>' +
            // A yellow pin is allowed and saved with allow_unsafe_pins; this
            // line says so (wizUpdatePinWarn). Red pins stop the Next button.
            '<p id="wiz-pinwarn" class="hint" style="display:none;color:var(--warn);margin-top:10px"></p>' +
          '</div>' +
          // Step 4
          '<div class="wiz-step" data-step="4">' +
            '<div class="label" style="margin-bottom:8px;font-size:12px;color:var(--text-3);font-weight:600">' + esc(ieT("iotExt.reviewConfigLabel")) + '</div>' +
            '<pre id="wiz-json" style="background:var(--panel-2);border:1px solid var(--border);border-radius:6px;padding:14px;font-family:var(--mono);font-size:11.5px;line-height:1.7;overflow:auto;white-space:pre-wrap"></pre>' +
            '<p style="font-size:12px;color:var(--text-3);margin-top:10px">' + esc(ieT("iotExt.savingWillReload")) + '</p>' +
          '</div>' +
        '</div>' +
        '<div class="modal-foot">' +
          '<button class="btn" id="wizPrev" style="visibility:hidden"><span data-icon="arrow-left"></span> ' + esc(ieT("common.back")) + '</button>' +
          '<span class="mono" style="color:var(--text-3);font-size:11px" id="wizStepLabel">' + esc(ieT("iotExt.wizStepOf4", { n: 1, label: ieT(_wizLabelKeys[0]) })) + '</span>' +
          '<button class="btn primary" id="wizNext">' + esc(ieT("iotExt.next")) + ' <span data-icon="arrow-right"></span></button>' +
        '</div>' +
      '</div>';

    document.body.appendChild(wiz);
    reIcons(wiz);
    _wizardEl = wiz;

    // Type card selection
    wiz.querySelectorAll(".wiz-type-card").forEach(function (c) {
      c.addEventListener("click", function () {
        wizPickCard(wiz, c);
        var id = document.getElementById("wiz-id");
        if (id && id.value === "new_sensor") id.value = c.dataset.type + "_1";
        var nm = document.getElementById("wiz-name");
        if (nm) nm.value = c.querySelector(".wiz-type-name").textContent + " sensor";
        // Pre-select the interface from the card's meta ("I2C · …",
        // "UART · …", "Pulse") so the right pin fields show on the next step.
        var metaEl = c.querySelector(".wiz-type-meta");
        var meta = ((metaEl && metaEl.textContent) || "").split("·")[0].trim().toUpperCase();
        // Keyed on the first "·"-separated word of the card's meta line, upper-cased:
      // "I2C · T/H/P" → "I2C". Every card's meta has to start with one of these
      // or its interface is not preselected and step 3 shows the wrong fields.
      var ifMap = { "I2C": "I2C", "UART": "UART", "PULSE": "Pulse", "ADC": "ADC", "1-WIRE": "1-Wire", "HTTP": "HTTP" };
        var ifaceEl = document.getElementById("wiz-iface");
        if (ifaceEl && ifMap[meta]) { ifaceEl.value = ifMap[meta]; wizUpdateIfaceFields(); }
      });
    });
    // Select first by default
    var first = wiz.querySelector(".wiz-type-card");
    if (first) wizPickCard(wiz, first);

    // Interface → show only the relevant pin fields (and refresh once now).
    var ifaceSel = wiz.querySelector("#wiz-iface");
    if (ifaceSel) ifaceSel.addEventListener("change", wizUpdateIfaceFields);
    wizUpdateIfaceFields();

    wiz.querySelector("#wizClose").addEventListener("click", closeWizard);
    _dialogBackdrop(wiz, closeWizard);

    wiz.querySelector("#wizPrev").addEventListener("click", function () {
      if (_wizStep > 1) { _wizStep--; updateWizard(); }
    });
    wiz.querySelector("#wizNext").addEventListener("click", function () {
      if (_wizStep < 4) {
        // The pin check is wired on the first open, once the board context
        // arrives: leaving step 3 before that waits for it, so a pin the
        // board cannot use is not saved unchecked.
        if (_wizStep === 3 && !_wizPins && _wizPinsReady) {
          var btn = this;
          btn.disabled = true;
          _wizPinsReady.then(function () { btn.disabled = false; btn.click(); });
          return;
        }
        if (_wizStep === 3 && _wizPins && !_wizPins()) {
          showToast(ieT("pins.fixPins"), "", "err");
          return;
        }
        if (_wizStep === 3) buildWizReview();
        _wizStep++;
        updateWizard();
      } else {
        wizardSave();
      }
    });
  }

  function wizPickCard(wiz, card) {
    wiz.querySelectorAll(".wiz-type-card").forEach(function (x) {
      x.classList.toggle("selected", x === card);
      x.setAttribute("aria-pressed", x === card ? "true" : "false");
    });
  }

  // Keyboard for a dialog: Escape closes it, Tab stays inside, and the focus
  // goes back to what opened it. Returns the function that lets go.
  // A click beside a dialog closes it, unless something was already filled in:
  // then only its own buttons and Escape do. `box` is the backdrop.
  function _dialogBackdrop(box, close) {
    function touched() { box._touched = true; }
    box.addEventListener("input", touched);
    box.addEventListener("change", touched);
    box.addEventListener("click", function (e) {
      if (clickedBackdrop(e, box) && !box._touched) close();
    });
  }

  function _dialogKeys(box, close) {
    var opener = document.activeElement;
    function onKey(e) {
      if (e.key === "Escape") { e.preventDefault(); close(); return; }
      if (e.key !== "Tab") return;
      var all = [].filter.call(box.querySelectorAll("button, input, select, textarea, a[href]"), function (el) {
        return !el.disabled && el.offsetParent !== null && getComputedStyle(el).visibility !== "hidden";
      });
      if (!all.length) return;
      var first = all[0], last = all[all.length - 1], at = document.activeElement;
      if (!box.contains(at)) { e.preventDefault(); first.focus(); }
      else if (e.shiftKey && at === first) { e.preventDefault(); last.focus(); }
      else if (!e.shiftKey && at === last) { e.preventDefault(); first.focus(); }
    }
    document.addEventListener("keydown", onKey);
    return function () {
      document.removeEventListener("keydown", onKey);
      if (opener && opener.isConnected && opener.focus) opener.focus();
    };
  }

  function updateWizard() {
    if (!_wizardEl) return;
    _wizardEl.querySelectorAll(".wiz-step").forEach(function (s) {
      s.classList.toggle("active", +s.dataset.step === _wizStep);
    });
    _wizardEl.querySelectorAll(".wiz-dot").forEach(function (d, i) {
      d.classList.toggle("done",   i + 1 < _wizStep);
      d.classList.toggle("active", i + 1 === _wizStep);
    });
    if (_wizStep === 3 && _wizPins) _wizPins();   // its fields are visible now
    setEl("wizStepLabel", ieT("iotExt.wizStepOf4", { n: _wizStep, label: ieT(_wizLabelKeys[_wizStep - 1]) }));
    var prev = document.getElementById("wizPrev");
    if (prev) prev.style.visibility = _wizStep === 1 ? "hidden" : "visible";
    var next = document.getElementById("wizNext");
    if (next) {
      next.innerHTML = _wizStep === 4
        ? '<span data-icon="check"></span> ' + esc(ieT("iotExt.saveAndReload"))
        : esc(ieT("iotExt.next")) + ' <span data-icon="arrow-right"></span>';
      reIcons(next);
    }
  }

  // Show only the pin/config fields that belong to the selected interface.
  function wizUpdateIfaceFields() {
    if (!_wizardEl) return;
    var ifaceEl = _wizardEl.querySelector("#wiz-iface");
    if (!ifaceEl) return;
    var iface = (ifaceEl.value || "I2C").toLowerCase();   // i2c|uart|gpio|adc|1-wire
    _wizardEl.querySelectorAll(".wiz-if").forEach(function (el) {
      var list = (el.getAttribute("data-if") || "").split(" ");
      el.style.display = (list.indexOf(iface) >= 0) ? "" : "none";
    });
    if (_wizPins) _wizPins(); else wizUpdatePinWarn();
  }

  // ── Pins (www/js/pins.js, context shared with sensors.js) ─────────────────
  var _wizPins = null, _wizSensors = null, _wizPinsReady = null;
  function wizPinField(id, label, value, ifaces) {
    var ctx = (typeof CL_PINS !== "undefined" && CL_PINS.ctx) || null;
    return Pins.field(id, label, value, ctx, { target: id, cls: "wiz-if", attrs: ' data-if="' + ifaces + '"' });
  }
  function wizIds() {
    var iface = ((document.getElementById("wiz-iface") || {}).value || "I2C").toLowerCase();
    return iface === "i2c" ? ["wiz-sda", "wiz-scl"] : iface === "uart" ? ["wiz-rx", "wiz-tx"]
         : iface === "http" ? [] : ["wiz-pin"];
  }
  function wizGpio(id) {
    var inp = _wizardEl && _wizardEl.querySelector('input[data-pin="' + id + '"]');
    var ctx = (typeof CL_PINS !== "undefined" && CL_PINS.ctx) || null;
    return inp ? Pins.parse(ctx, inp.value).gpio : null;
  }
  function wizWirePins(wiz) {
    if (!window.Pins || typeof clPinsReady !== "function") return;
    var sensorsReady = fetchWithTimeout("/api/platform_config", {}, 15000)
      .then(function (r) { return r.ok ? r.json() : {}; })
      .then(function (c) { _wizSensors = (c && c.sensors) || []; })
      .catch(function () { _wizSensors = []; });
    var ready = _wizPinsReady = Promise.all([clPinsReady(), sensorsReady]);
    ready.then(function () { if (_wizPinsReady === ready) _wizPinsReady = null; });
    ready.then(function () {
      if (!wiz.isConnected) return;
      var ctx = CL_PINS.ctx || { profile: null, board: null };
      wiz.querySelectorAll("input[data-pin]").forEach(function (inp) {
        var hid = wiz.querySelector('input[name="' + inp.getAttribute("data-pin-target") + '"]');
        if (hid && document.activeElement !== inp) inp.value = Pins.text(ctx, parseInt(hid.value, 10));
      });
      var step = wiz.querySelector('.wiz-step[data-step="3"]');
      _wizPins = Pins.wire(step, ctx, function () {
        var out = [];
        wizIds().forEach(function (id) {
          var g = wizGpio(id);
          if (g == null) return;
          var k = id.slice(4);
          out.push({ key: id, g: g, who: ((document.getElementById("wiz-id") || {}).value || "") + " " + k.toUpperCase(),
                     share: (k === "sda" || k === "scl") ? "i2c0:" + k : "" });
        });
        return out.concat(Pins.hardwareUses(CL_PINS.hw), Pins.sensorUses(_wizSensors));
      }, wizUpdatePinWarn);
    });
  }

  // The yellow-pin line: shown when a pin of the chosen interface needs
  // allow_unsafe_pins, which buildWizReview() then sets.
  function wizUpdatePinWarn() {
    var warn = document.getElementById("wiz-pinwarn");
    if (!warn || !window.Pins || typeof CL_PINS === "undefined") return;
    var on = Pins.needsUnsafe(CL_PINS.ctx, wizIds().map(wizGpio));
    warn.style.display = on ? "" : "none";
    warn.textContent = on ? ieT("pins.unsafeAuto") : "";
  }

  function buildWizReview() {
    var typeCard = _wizardEl.querySelector(".wiz-type-card.selected");
    var typeVal  = typeCard ? typeCard.dataset.type : "unknown";
    var idVal    = (document.getElementById("wiz-id")    || {}).value || "new_sensor";
    var zoneVal  = (document.getElementById("wiz-zone")  || {}).value || "indoor";
    var nameVal  = (document.getElementById("wiz-name")  || {}).value || "";
    var ifaceVal = (document.getElementById("wiz-iface") || {}).value || "I2C";
    var intVal   = (document.getElementById("wiz-int")   || {}).value || "10000";
    var iface    = ifaceVal.toLowerCase();

    var nodeVal  = (document.getElementById("wiz-node")  || {}).value || "";

    // Read an integer field by id; return `def` when blank/missing/non-numeric.
    function pinVal(id, def) {
      var g = wizGpio(id);
      return g == null ? def : g;
    }

    var obj = {
      id:               idVal,
      type:             typeVal,
      zone:             zoneVal,
      name:             nameVal,
      enabled:          true,
      interface:        iface,
      read_interval_ms: parseInt(intVal, 10),
    };
    if (window.Pins && typeof CL_PINS !== "undefined" && CL_PINS.ctx &&
        Pins.needsUnsafe(CL_PINS.ctx, wizIds().map(wizGpio))) {
      obj.allow_unsafe_pins = true;   // a yellow pin: the page said why, the firmware needs the flag
    }

    // Interface-specific pins/keys — must match the SensorManager plugin schema.
    if (iface === "http") {
      // A remote node has no pins at all: it is named, not wired. Falling
      // through to the else below wrote `pin: 4` — the hidden data-pin
      // field's default — into every remote sensor. RemoteNodeSensor ignores
      // it, so nothing broke; it was still a lie in the config file.
      if (nodeVal) obj.node = nodeVal;
    } else if (iface === "i2c") {
      var addrVal = (document.getElementById("wiz-addr") || {}).value || "0x76";
      obj.address = parseInt(addrVal, 16) || parseInt(addrVal, 10) || 0;
      obj.sda     = pinVal("wiz-sda", -1);
      obj.scl     = pinVal("wiz-scl", -1);
    } else if (iface === "uart") {
      obj.uart_rx = pinVal("wiz-rx", -1);   // required by SDS011/PMS5003 plugins
      obj.uart_tx = pinVal("wiz-tx", -1);   // optional (-1 = RX-only)
      // Baud is not a pin: pinVal() looks up input[data-pin], so read it directly.
      var baudVal = parseInt((document.getElementById("wiz-baud") || {}).value, 10);
      obj.baud    = baudVal > 0 ? baudVal : 9600;
    } else {
      // gpio (pulse) / adc / 1-wire — single data pin
      obj.pin     = pinVal("wiz-pin", -1);
    }

    var pre = document.getElementById("wiz-json");
    if (pre) pre.textContent = JSON.stringify(obj, null, 2);
  }

  function wizardSave() {
    // Build the sensor object from the review step
    var pre = document.getElementById("wiz-json");
    var obj;
    try { obj = pre ? JSON.parse(pre.textContent) : null; } catch (e) { obj = null; }
    if (!obj) { showToast(ieT("iotExt.parseError"), ieT("iotExt.couldNotReadSensorConfig"), "err"); return; }

    // Sensors live in platform_config.json, not the binary config, and there is
    // no single-sensor endpoint (the old /save_corelogic + add_sensor never
    // existed → 404). Mirror the Core Logic page: fetch the current platform
    // config, append/replace the sensor in its `sensors` array, and POST the
    // whole document to /save_platform via postWithCsrf (handles the csrf token
    // + 403 retry, same as pcfgSave()).
    fetchWithTimeout("/api/platform_config", {}, 15000)
      // 404: a device with no such file yet, which starts from the default.
      .then(function (r) { return r.ok ? r.json() : r.status === 404 ? JSON.parse(JSON.stringify(_PCFG_DEFAULT)) : null; })
      .then(function (cfg) {
        if (!cfg || typeof cfg !== "object") throw new Error("platform config unavailable");
        if (!Array.isArray(cfg.sensors)) cfg.sensors = [];
        // Replace a sensor with the same id if present, else append.
        var idx = -1;
        for (var i = 0; i < cfg.sensors.length; i++) {
          if (cfg.sensors[i] && cfg.sensors[i].id === obj.id) { idx = i; break; }
        }
        if (idx >= 0) cfg.sensors[idx] = obj; else cfg.sensors.push(obj);
        return postWithCsrf("/save_platform", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify(cfg),
        }, 30000);
      })
      // Parse the body even on a non-2xx response so the server's own error
      // (e.g. {ok:false,error:"busy"} on 503) surfaces instead of a generic
      // fallback message.
      .then(function (r) { return r ? r.json() : null; })
      .then(function (res) {
        if (res && res.ok) {
          closeWizard();
          showToast(ieT("iotExt.sensorAdded"), obj.id + " · " + ieT("iotExt.deviceRestartingToApply"), "ok");
          // /save_platform only writes platform_config.json — the running
          // pipeline keeps the old config until reloaded. Mirror the Core Logic
          // page: signal a reload (sets shouldRestart server-side; not CSRF-
          // gated). Refresh the list once the device is back up.
          postWithCsrf("/api/platform_reload", { method: "POST" }, 30000).catch(function () {});
          setTimeout(function () { if (typeof sensorsLoad === "function") sensorsLoad(); }, 6000);
        } else {
          showToast(ieT("iotExt.saveFailed"), (res && res.error) || ieT("iotExt.checkFirmwareLogs"), "err");
        }
      })
      .catch(function (e) {
        showToast(ieT("iotExt.saveFailed"), (e && e.message) ? e.message : ieT("iotExt.couldNotReachDevice"), "err");
      });
  }

  function openWizard() {
    if (!_wizardEl) buildWizardModal();
    // Live hints under each pin, once the board context is in. On the first
    // open, not when the modal is built with the pages: that was three device
    // requests (board profiles, pins, platform config) on every page load.
    if (!_wizardEl._pinsWired) { _wizardEl._pinsWired = true; wizWirePins(_wizardEl); }
    _wizStep = 1;
    _wizardEl._touched = false;
    updateWizard();
    _wizardEl.classList.add("visible");
    if (_wizKeys) _wizKeys();
    _wizKeys = _dialogKeys(_wizardEl, closeWizard);
    var card = _wizardEl.querySelector(".wiz-type-card.selected") || _wizardEl.querySelector(".wiz-type-card");
    if (card) card.focus();
  }

  function closeWizard() {
    if (_wizardEl) _wizardEl.classList.remove("visible");
    if (_wizKeys) { _wizKeys(); _wizKeys = null; }
  }

  window.openSensorWizard = openWizard;   // the command palette's "Add sensor"

  // Register openWizard / closeWizard in the handler registry
  registerHandlers({ openSensorWizard: openWizard, clAddSensor: openWizard, alNewRule: alNewRule,
    alEditRule: alEditRule, alDeleteRule: alDeleteRule, alWakeRule: alWakeRule,
    alReload: function () { _loadAlertsData(); } });

  // ─── Keyboard shortcuts for new pages (G O / G A) ─────────────────────────
  // core.js already handles G+D/L/S/F/C/U. We hook the same keydown so the
  // two-key sequences share the same timing context.
  (function () {
    var gWait = false, gTimer = null;
    var extraMap = { o: "overview", a: "alerts" };

    document.addEventListener("keydown", function (ev) {
      if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
      var tag = (ev.target.tagName || "").toLowerCase();
      if (tag === "input" || tag === "textarea" || tag === "select" || ev.target.isContentEditable) return;

      var key = (ev.key || "").toLowerCase();

      if (key === "g" && !gWait) {
        gWait = true;
        clearTimeout(gTimer);
        gTimer = setTimeout(function () { gWait = false; }, 1200);
        return;
      }
      if (gWait && extraMap[key]) {
        gWait = false;
        clearTimeout(gTimer);
        ev.preventDefault();
        if (typeof navigateTo === "function") navigateTo(extraMap[key]);
      }
    }, true); // capture so we run before core.js handler resets the G flag
  })();

  // ─── KB shortcut hints for new nav items ──────────────────────────────────
  function addKbdHints() {
    var hints = { overview: ["G","O"], alerts: ["G","A"] };
    Object.keys(hints).forEach(function (page) {
      var item = document.querySelector('.nav-item[data-page="' + page + '"]');
      if (!item || item.querySelector(".kbd")) return;
      var kbd = document.createElement("span");
      kbd.className = "kbd";
      kbd.setAttribute("aria-hidden", "true");
      hints[page].forEach(function (k) {
        var s = document.createElement("span");
        s.className = "key";
        s.textContent = k;
        kbd.appendChild(s);
      });
      item.appendChild(kbd);
    });
  }
  addKbdHints();

  // ─── Language switch ──────────────────────────────────────────────────────
  // Overview and Alerts have no HTML partial to re-fetch and no data-i18n
  // attributes for I18n.apply() to walk — buildOverviewPage()/buildAlertsPage()
  // generate the whole section from ieT() strings, and both guard on the
  // section already existing.  So drop the section and build it again.  The
  // builders re-mount their deck and re-fetch, which costs one request to a
  // device on the local network, on an action the user takes by hand.
  document.addEventListener("i18n:change", function () {
    [["page-overview", buildOverviewPage, function () { _overviewDeck = null; }],
     ["page-alerts",   buildAlertsPage,   function () { _alertsDeck   = null; }]
    ].forEach(function (p) {
      var old = document.getElementById(p[0]);
      if (!old) return;                    // never visited — nothing is stale
      var wasActive = old.classList.contains("active");
      old.parentNode.removeChild(old);
      p[2]();
      p[1]();
      var fresh = document.getElementById(p[0]);
      // The router sets .active when the hash changes; it will not fire again
      // for a language toggle, so carry the flag over ourselves.
      if (fresh && wasActive) fresh.classList.add("active");
    });
  });

})();
