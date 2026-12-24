/**
 * /www/js/settings.js — all settings sub-pages, changelog, OTA update
 * Loaded after core.js. Depends on globals from core.js (CFG, ST, utils,
 * settingsSave, showRestartPopup) and on /save_* + /api/* endpoints.
 */
"use strict";

// ============================================================================
// ══ SETTINGS: DEVICE ══
// ============================================================================
function sdInit() {
  // Reset changelog state on every page enter so re-navigation works cleanly
  changelogLoaded = false;
  var clEl = document.getElementById("changelog");
  var chev = document.getElementById("changelogChevron");
  if (clEl) clEl.classList.add("hidden");
  if (chev) chev.style.transform = "";

  pageNeeds("settings_device", "status", "load");
  getStatus()
    .then(function (d) {
      ST = d;
      pageNeeds("settings_device", "status", "ok");
      setVal("sd-devName", d.device || d.deviceName);
      setVal("sd-devId", d.deviceId);
      setVal(
        "sd-defaultStorage",
        d.defaultStorageView !== undefined ? d.defaultStorageView : 0,
      );
      setChk("sd-forceWS", d.forceWebServer);

      // System Info card — matches original .ino "System Info" card content
      var info = document.getElementById("sysInfo");
      if (info) {
        var sdT = window.I18n ? I18n.t : function (k) { return k; };
        info.innerHTML =
          "<div><strong>" + sdT("settingsPages.devFirmware") + '</strong><div class="text-primary">' +
          esc(d.version || "-") +
          "</div></div>" +
          "<div><strong>" + sdT("settingsPages.devBootCount") + "</strong><div>" +
          esc(d.boot || 0) +
          "</div></div>" +
          "<div><strong>" + sdT("settingsPages.devMode") + "</strong><div>" +
          esc(d.mode || "-") +
          "</div></div>" +
          "<div><strong>" + sdT("settingsPages.devFreeHeap") + "</strong><div>" +
          fmtBytes(d.heap) +
          "</div></div>" +
          "<div><strong>" + sdT("settingsPages.devCpu") + "</strong><div>" +
          esc(d.cpu || "-") +
          " MHz</div></div>" +
          "<div><strong>" + sdT("settingsPages.devChip") + "</strong><div>" +
          esc(d.chip || "-") +
          "</div></div>";
      }
    })
    .catch(function () { pageNeeds("settings_device", "status", "fail", sdInit); });
}

function regenDevId() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  if (!confirm(t("settingsPages.confirmRegenId"))) return;
  getCsrfToken().then(function (token) {
    var url = "/api/regen-id" + (token ? "?csrf=" + encodeURIComponent(token) : "");
    fetchWithTimeout(url, { method: "POST" }, 30000)
      .then(function (r) {
        if (r.status === 403) {
          window.__csrfToken = null;
          throw new Error(t("settingsPages.errCsrfRejected"));
        }
        return r.text();
      })
      .then(function (id) {
        var inp = document.getElementById("sd-devId");
        if (inp) {
          inp.value = id.trim();
          inp.disabled = false;
        }
        showToast(t("settingsPages.newIdGenerated", { id: id.trim() }), "success");
      })
      .catch(function (e) {
        showToast(t("settingsPages.errGeneric", { err: e }), "error");
      });
  });
}

// Matches original: function toggleManualId(id)
function toggleManualId(id) {
  var el = document.getElementById(id);
  if (el) el.disabled = !el.disabled;
}

// ============================================================================
// ══ CHANGELOG ══
// Matches original .ino Device page inline JS:
//   fetch('/api/changelog') → render ## sections → first block highlighted
// ============================================================================

// Matches original: onclick="changelogToggle()" on card-head
function changelogToggle() {
  var el = document.getElementById("changelog");
  if (!el) return;

  var isHidden = el.classList.contains("hidden");
  if (isHidden) {
    el.classList.remove("hidden");
    if (!changelogLoaded) changelogLoad();
  } else {
    el.classList.add("hidden");
  }

  // Rotate chevron indicator — matches original .ino #sd-changelogChevron
  var chev = document.getElementById("changelogChevron");
  if (chev)
    chev.style.transform = el.classList.contains("hidden")
      ? ""
      : "rotate(180deg)";
}

// Used by error close button inside changelog body
function changelogClose(ev) {
  if (ev) ev.stopPropagation();
  var el = document.getElementById("changelog");
  if (el) el.classList.add("hidden");
  var chev = document.getElementById("changelogChevron");
  if (chev) chev.style.transform = "";
}

// Matches original .ino Device page:
//   fetch('/api/changelog').then(r=>r.ok?r.text():...).then(txt=>{ render ## sections })
function changelogLoad() {
  var el = document.getElementById("changelog");
  if (!el) return;
  var t = window.I18n ? I18n.t : function (k) { return k; };
  el.innerHTML = "<div class='text-muted' style='padding:.5rem'>" + esc(t("common.loading")) + "</div>";

  fetchWithTimeout("/api/changelog", {}, 15000)
    .then(function (r) {
      if (!r.ok) throw new Error("not found");
      return r.text();
    })
    .then(function (txt) {
      changelogLoaded = true; // mark loaded — re-open skips fetch

      var html = "";
      var lines = txt.trim().split("\n");
      var inVer = false;
      var currentMarked = false;
      var hasEntries = false; // local var — not leaked to global scope

      lines.forEach(function (rawLine) {
        var line = rawLine.trim();
        if (!line) return;
        if (line.indexOf("##") === 0) {
          hasEntries = true;
          if (inVer) html += "</ul></div>";
          var ver = line.substring(2).trim();
          var isCur = !currentMarked;
          if (isCur) currentMarked = true;
          html +=
            '<div style="margin-top:.5rem;padding:.5rem;border-radius:4px;' +
            (isCur
              ? "background:var(--accent);color:var(--accent-fg)"
              : "background:var(--border);color:var(--text-muted)") +
            '">' +
            "<strong>" +
            esc(ver) +
            "</strong>" +
            '<ul style="margin:.5rem 0 0 1rem;padding:0;font-size:.9rem">';
          inVer = true;
        } else if (line.indexOf("-") === 0 && inVer) {
          html += "<li>" + esc(line.substring(1).trim()) + "</li>";
        }
      });

      if (inVer) html += "</ul></div>";
      if (!hasEntries)
        html += "<div class='text-muted'>" + esc(t("settingsPages.devChangelogNoEntries")) + "</div>";
      el.innerHTML = html;
    })
    .catch(function () {
      changelogLoaded = false; // allow retry on next open
      el.innerHTML =
        "<div style='display:flex;justify-content:flex-end;margin-bottom:.5rem'>" +
        '<button type="button" class="btn" data-click="changelogClose">✖ ' + esc(t("common.close")) + '</button></div>' +
        "<div class='alert alert-warning'>" + t("settingsPages.devChangelogNotFound") + "</div>";
    });
}

// ============================================================================
// ══ SETTINGS: HARDWARE ══
// ============================================================================
// First settings page migrated to schema-driven Form.bind (Pass 4 A3).
// The HTML partial provides only #hw-host; the entire form is rendered
// from hwSchema() against CFG.hardware.
// Built by a function (not a static object) so the labels/hints pick up
// the current I18n language every time hwInit() runs (Form.bind re-renders
// from scratch on every page visit — same pattern as hubStatusInit()).
// `noFlow`: a build without the flow meter hides what only the water logger
// uses: the flush buttons and flow sensor pins, the flow LED test, and the
// button level once no button is wired. Hidden, not left out: the fields
// still post what they hold. A pin that holds a GPIO stays in view whatever
// the build, since the firmware still sets its pull-up (initHardware) and it
// can only be cleared where it is seen.
function hwSchema(ctx, cpuMaxMHz, noFlow, hw) {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  hw = hw || {};
  var wired = function (k) { var v = parseInt(hw[k], 10); return v >= 0 && v < 255; };
  var hidePin = function (k) { return !!noFlow && !wired(k); };
  var noButtons = !wired("pinWifiTrigger") && !wired("pinWakeupFF") && !wired("pinWakeupPF");
  // 240 MHz only where the chip runs it (S3); the firmware says which.
  var cpuOpts = [["80", "80 MHz"], ["160", "160 MHz"]];
  if (cpuMaxMHz >= 240) cpuOpts.push(["240", "240 MHz"]);
  return {
    saveUrl: "/save_hardware",
    restart: true,
    confirm: t("settingsPages.hwConfirmSave"),
    submitLabel: "💾 " + t("settingsPages.hwSubmitSaveRestart"),
    sections: [
      { title: "💾 " + t("settingsPages.hwSectionStorage"), fields: [
          { name: "storageType", label: t("settingsPages.hwStorageType"), type: "select", options: [
              ["0", t("settingsPages.hwStorageLittleFs")],
              ["1", t("settingsPages.hwStorageSdSpi")],
          ]},
          { row: [
              { name: "pinSdCS",   label: t("settingsPages.hwCs"),   type: "pin", pinCtx: ctx, showWhen: { storageType: "1" } },
              { name: "pinSdMOSI", label: t("settingsPages.hwMosi"), type: "pin", pinCtx: ctx, showWhen: { storageType: "1" } },
              { name: "pinSdMISO", label: t("settingsPages.hwMiso"), type: "pin", pinCtx: ctx, showWhen: { storageType: "1" } },
              { name: "pinSdSCK",  label: t("settingsPages.hwSck"),  type: "pin", pinCtx: ctx, showWhen: { storageType: "1" } },
          ]},
      ]},
      { title: "😴 " + t("settingsPages.hwSectionWakeup"), hidden: !!noFlow && noButtons, fields: [
          { name: "wakeupMode", label: t("settingsPages.hwButtonActiveLevel"), type: "select",
            hint: t("settingsPages.hwWakeupHint"),
            options: [
              ["0", t("settingsPages.hwActiveHigh")],
              ["1", t("settingsPages.hwActiveLow")],
          ]},
          { name: "debounceMs", label: t("settingsPages.hwDebounce"), type: "number",
            min: 20, max: 500,
            hint: t("settingsPages.hwDebounceHint") },
      ]},
      { title: "🔘 " + t("settingsPages.hwSectionPins"),
        hint: t("settingsPages.hwPinsHint"),
        fields: [
          { row: [
              { name: "pinWifiTrigger", label: t("settingsPages.hwWifiTrigger"),  type: "pin", pinCtx: ctx },
              { name: "pinWakeupFF", hidden: hidePin("pinWakeupFF"),    label: t("settingsPages.hwFullFlushBtn"), type: "pin", pinCtx: ctx },
              { name: "pinWakeupPF", hidden: hidePin("pinWakeupPF"),    label: t("settingsPages.hwPartFlushBtn"), type: "pin", pinCtx: ctx },
              { name: "pinFlowSensor", hidden: hidePin("pinFlowSensor"),  label: t("settingsPages.hwFlowSensor"),   type: "pin", pinCtx: ctx },
          ]},
      ]},
      { title: "🕐 " + t("settingsPages.hwSectionRtc"), fields: [
          { row: [
              { name: "pinRtcCE",   label: t("settingsPages.hwCeRst"),   type: "pin", pinCtx: ctx },
              { name: "pinRtcIO",   label: t("settingsPages.hwIoDat"),   type: "pin", pinCtx: ctx },
              { name: "pinRtcSCLK", label: t("settingsPages.hwClkSclk"), type: "pin", pinCtx: ctx },
          ]},
      ]},
      { title: "⚡ " + t("settingsPages.hwSectionCpuFreq"), fields: [
          { row: [
              { name: "activeCpuMHz", label: t("settingsPages.hwCpuActive"), type: "select",
                hint: t("settingsPages.hwCpuActiveHint"), options: cpuOpts },
              { name: "cpuFreqMHz", label: t("settingsPages.hwCpuLogging"), type: "select",
                hint: t("settingsPages.hwCpuLoggingHint"), options: cpuOpts },
          ]},
      ]},
      // Flow-meter LED diagnostics, migrated here when the standalone
      // settings_flowmeter page was retired (PR #105 follow-up). The fields
      // live on config.flowMeter; hwInit() merges them into the binding object.
      { title: "💧 " + t("settingsPages.hwFmSectionTitle"), hidden: noFlow, fields: [
          { name: "testMode", label: t("settingsPages.hwFmEnableBlink"), type: "checkbox",
            hint: t("settingsPages.hwFmEnableBlinkHint") },
          { name: "blinkDuration", label: t("settingsPages.hwBlinkDuration"), type: "number",
            min: 50, max: 2000,
            hint: t("settingsPages.hwBlinkDurationHint") },
      ]},
    ],
  };
}

function hwInit() {
  // The board profile and its header drawing come first: the pin fields show
  // the board's own labels, and the page draws which pads are taken.
  var pinsReady = window.Pins ? Pins.load().catch(function () { return null; }) : Promise.resolve(null);
  // Which features this build has (caps): the form hides what it lacks.
  var statusReady = getStatus().catch(function () { return null; });
  // Built again from what the device answers; a form left over from an
  // earlier visit must not be there to save if this read fails.
  var host = document.getElementById("hw-host");
  if (host) host.innerHTML = "";
  loadSettings("settings_hardware", hwInit, function (d) {
    return Promise.all([pinsReady, statusReady]).then(function (res) {
      var pdata = res[0], st = res[1];
      var hw = d.hardware || {};
      var defaults = {
        storageType: 0, wakeupMode: 0, debounceMs: 100, cpuFreqMHz: 80,
        activeCpuMHz: 160, cpuMaxMHz: 160,
      };
      for (var k in defaults) if (hw[k] === undefined) hw[k] = defaults[k];
      // 0 is "the default", which is 160; the select has no 0.
      if (!hw.activeCpuMHz) hw.activeCpuMHz = 160;

      // Flow-meter diagnostics migrated from settings_flowmeter (PR #105).
      // Merge fm.testMode / fm.blinkDuration into the binding object so the
      // unified hardware form renders them. /save_hardware already accepts
      // both params and writes them back into config.flowMeter.
      var fm = d.flowMeter || {};
      hw.testMode      = !!fm.testMode;
      hw.blinkDuration = fm.blinkDuration > 0 ? fm.blinkDuration : 250;

      // Wired even without a board context: Pins.wire() is what copies each
      // typed pin into the hidden input the form POSTs, so skipping it when
      // the profile list failed to load sent the old GPIOs and said "saved".
      var ctx = pdata ? Pins.ctx(pdata, pdata.active) : { profile: null, board: null };
      var noFlow = !!(st && st.caps && st.caps.flowmeter === false);
      var form = Form.bind("hw-host", hwSchema(ctx, hw.cpuMaxMHz, noFlow, hw), hw);
      if (form && window.Pins) hwWirePins(form, ctx);

      var th = (ST && ST.theme) || (CFG && CFG.theme) || {};
      if (th.boardDiagramPath) {
        var card = document.getElementById("boardDiagramCard");
        var img  = document.getElementById("boardDiagram");
        if (card) card.style.display = "block";
        if (img)  img.src = th.boardDiagramPath + "?v=" + Date.now();
      }
    });
  });
  // Chunk G: sensor list moved here from the (legacy) Flow Meter page.
  if (document.getElementById("cl-sensors-list") && typeof clLoad === "function") {
    clLoad();
  }
}

// Live hints under every pin field, the drawn header, and a submit that
// stops on a red pin. Uses = this form's visible pins + the enabled sensors
// (PCFG, loaded by clLoad on the same page), so a button put on a sensor's
// SDA is caught here rather than by a sensor that silently never answers.
function hwWirePins(form, ctx) {
  var map = document.getElementById("hwPinMap");
  var hintEl = document.getElementById("hwPinMapHint");
  var mapCard = document.getElementById("hwPinMapCard");
  if (mapCard) mapCard.style.display = ctx.profile ? "" : "none";   // nothing to draw without one
  if (hintEl) hintEl.textContent = ctx.board ? I18n.t("pins.boardHint") : I18n.t("pins.gridHint");
  function uses() {
    var out = [];
    form.querySelectorAll("input[data-pin]").forEach(function (inp) {
      if (inp.offsetParent === null) return;         // hidden: SD pins off LittleFS
      var r = Pins.parse(ctx, inp.value), key = inp.getAttribute("data-pin");
      if (r.gpio != null) out.push({ key: key, g: r.gpio, who: Pins.hwLabel(key) });
    });
    var sensors = (typeof PCFG !== "undefined" && PCFG && PCFG.sensors) || [];
    return out.concat(Pins.sensorUses(sensors));
  }
  var repaint = Pins.wire(form, ctx, uses, function (u) {
    if (map) map.innerHTML = Pins.diagram(ctx, u);
  });
  // The sensor list loads on its own; repaint once it has, so its pins show.
  window.hwPinsRepaint = repaint;
  // Form.bind's submit listener is on the form itself; a capture listener on
  // the form runs before it, so a red pin stops the save there.
  form.addEventListener("submit", function (ev) {
    if (repaint()) return;
    ev.preventDefault();
    ev.stopImmediatePropagation();
    showToast(I18n.t("pins.fixPins"), "err");
  }, true);
}

// ============================================================================
// ══ SETTINGS: THEME ══
// ============================================================================
function thInit() {
  // Wire .seg buttons → hidden #th-mode select.  Done once per init.
  var seg = document.getElementById("th-mode-seg");
  if (seg && !seg._wired) {
    seg._wired = true;
    seg.querySelectorAll("button").forEach(function (b) {
      b.addEventListener("click", function () {
        var v = b.getAttribute("data-v");
        seg.querySelectorAll("button").forEach(function (x) {
          x.classList.toggle("active", x === b);
        });
        var sel = document.getElementById("th-mode");
        if (sel) { sel.value = v; sel.dispatchEvent(new Event("change", { bubbles: true })); }
      });
    });
  }

  // Display Preferences — sync .seg active state to current localStorage values.
  // The actual apply happens in theme-boot.js pre-paint; this just reflects state.
  function _syncSeg(id, def, key) {
    var el = document.getElementById(id);
    if (!el) return;
    var cur;
    try { cur = localStorage.getItem(key); } catch (_) { cur = null; }
    if (!cur) cur = def;
    el.querySelectorAll("button").forEach(function (b) {
      b.classList.toggle("active", b.getAttribute("data-v") === cur);
    });
  }
  _syncSeg("th-density-seg", "comfortable", "uiDensity");
  _syncSeg("th-accent-seg",  "cyan",        "accentColor");
  loadSettings("settings_theme", thInit, function (d) {
    var th = d.theme || {};
    var mode = th.mode !== undefined ? th.mode : 0;
    setVal("th-mode", mode);
    if (seg) seg.querySelectorAll("button").forEach(function (b) {
      b.classList.toggle("active", String(b.getAttribute("data-v")) === String(mode));
    });
    setChk("th-icons", th.showIcons);

    var isDark =
      mode === 1 ||
      (mode === 2 &&
        window.matchMedia &&
        window.matchMedia("(prefers-color-scheme: dark)").matches);

    setVal("th-primary", th.primaryColor || "#275673");
    setVal("th-secondary", th.secondaryColor || "#4a5568");
    setVal("th-lightBg",   th.lightBgColor   || "#f0f2f5");
    setVal("th-darkBg",    th.darkBgColor    || "#0f172a");
    setVal("th-lightText", th.lightTextColor || "#2d3748");
    setVal("th-darkText",  th.darkTextColor  || "#e2e8f0");
    setVal("th-ff", th.ffColor || "#275673");
    setVal("th-pf", th.pfColor || "#7eb0d5");
    setVal("th-other", th.otherColor || "#a0aec0");
    setVal("th-bar", th.storageBarColor || "#27ae60");
    setVal("th-bar70", th.storageBar70Color || "#f39c12");
    setVal("th-bar90", th.storageBar90Color || "#e74c3c");
    setVal("th-barB", th.storageBarBorder || "#cccccc");
    setVal("th-logo", th.logoSource);
    setVal("th-favicon", th.faviconPath);
    setVal("th-board", th.boardDiagramPath);
    setVal("th-chartSrc", th.chartSource !== undefined ? th.chartSource : 0);
    var pr = document.getElementById("chartPathRow");
    if (pr)
      pr.style.display =
        th.chartSource == 0 || !th.chartSource ? "block" : "none";
    setVal("th-chartPath", th.chartLocalPath);
    setVal(
      "th-labelFmt",
      th.chartLabelFormat !== undefined ? th.chartLabelFormat : 0,
    );
  });
}

function themeSave(e, form) {
  if (e && e.preventDefault) e.preventDefault();
  if (!form) form = e && e.target;
  var fd = new FormData(form);

  var defs = {
    primaryColor: "#275673",
    secondaryColor: "#4a5568",
    lightBgColor: "#f0f2f5",
    lightTextColor: "#2d3748",
    darkBgColor: "#0f172a",
    darkTextColor: "#e2e8f0",
    ffColor: "#275673",
    pfColor: "#7eb0d5",
    otherColor: "#a0aec0",
    storageBarColor: "#27ae60",
    storageBar70Color: "#f39c12",
    storageBar90Color: "#e74c3c",
    storageBarBorder: "#cccccc",
  };

  for (var key in defs) {
    var val = fd.get(key);
    if (val && val.toLowerCase() === defs[key].toLowerCase()) {
      fd.set(key, "");
    }
  }

  var t = window.I18n ? I18n.t : function (k) { return k; };
  var btn = form.querySelector('button[type="submit"]');
  var old = btn.innerHTML;
  btn.innerHTML = t("settingsPages.saving");
  btn.disabled = true;

  function _sendTheme(isRetry) {
    getCsrfToken().then(function (token) {
      if (token) fd.set("csrf", token);
      fetchWithTimeout("/save_theme", { method: "POST", body: fd }, 30000)
        .then(function (r) {
          if (r.status === 403 && !isRetry) {
            window.__csrfToken = null;
            _sendTheme(true);
            return;
          }
          return r.json();
        })
        .then(function (d) {
          if (!d) return;
          btn.innerHTML = old;
          btn.disabled = false;
          if (d.ok) {
            var m = document.getElementById("th-msg");
            if (m)
              m.innerHTML =
                '<div class="alert alert-success mt-1 mb-1">' + esc(t("settingsPages.themeSavedRebooting")) + '</div>';
            setTimeout(function () { location.reload(); }, 1000);
          } else {
            showToast(t("settingsPages.saveFailed"), "error");
          }
        })
        .catch(function (err) {
          btn.innerHTML = old;
          btn.disabled = false;
          showToast(t("settingsPages.errGeneric", { err: err }), "error");
        });
    });
  }
  _sendTheme(false);
}

// Shared helper for Display Preferences — validates value, sets the
// data-* attribute on <html>, persists to localStorage, and updates the
// .active class on the clicked .seg button (gemini review PR #64).
function _applyUiPref(btn, attr, key, allowed) {
  var v = btn.getAttribute("data-v");
  if (allowed.indexOf(v) === -1) return;
  document.documentElement.setAttribute(attr, v);
  try { localStorage.setItem(key, v); } catch (_) {}
  var seg = btn.parentElement;
  if (seg) {
    seg.querySelectorAll("button").forEach(function (b) {
      b.classList.toggle("active", b === btn);
    });
  }
}

function accentSelect() {
  _applyUiPref(this, "data-accent", "accentColor", ["cyan", "amber", "green", "violet"]);
}

function densitySelect() {
  _applyUiPref(this, "data-density", "uiDensity", ["comfortable", "compact"]);
}

function themeToggleChartPath() {
  var pr = document.getElementById("chartPathRow"),
    sel = document.getElementById("th-chartSrc");
  if (pr && sel) pr.style.display = sel.value === "0" ? "block" : "none";
}

function themeRestoreDefault() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  if (!confirm(t("settingsPages.confirmRestoreTheme"))) return;
  var fd = new FormData();
  fd.append("themeMode", "0");
  fd.append("primaryColor", "");
  fd.append("secondaryColor", "");
  fd.append("lightBgColor", "");
  fd.append("lightTextColor", "");
  fd.append("darkBgColor", "");
  fd.append("darkTextColor", "");
  fd.append("ffColor", "");
  fd.append("pfColor", "");
  fd.append("otherColor", "");
  fd.append("storageBarColor", "");
  fd.append("storageBar70Color", "");
  fd.append("storageBar90Color", "");
  fd.append("storageBarBorder", "");
  function _sendRestore(isRetry) {
    getCsrfToken().then(function (token) {
      if (token) fd.set("csrf", token);
      fetchWithTimeout("/save_theme", { method: "POST", body: fd }, 30000)
        .then(function (r) {
          if (r.status === 403 && !isRetry) {
            window.__csrfToken = null;
            _sendRestore(true);
            return;
          }
          return r.json();
        })
        .then(function (d) {
          if (!d) return;
          if (d.ok) {
            showToast(t("settingsPages.themeRestoredRebooting"), "success");
            location.reload();
          } else {
            showToast(t("settingsPages.themeRestoreFailed"), "error");
          }
        })
        .catch(function () {
          showToast(t("settingsPages.themeRestoredRebooting"), "success");
          location.reload();
        });
    });
  }
  _sendRestore(false);
}

// ============================================================================
// ══ SETTINGS: NETWORK ══
// ============================================================================
function netInit() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  // A move to a new network may already be under way (started here earlier,
  // or on the Nodes page's banner) — show where it is.
  if (typeof ndHoCheck === "function") ndHoCheck();
  getStatus()
    .then(function (d) {
      ST = d;
      setEl(
        "net-status",
        d.wifi === "client"
          ? t("settingsPages.netConnectedTo", { network: d.network || "" })
          : t("settingsPages.netApModeStatus"),
      );
      var rssiVal = d.rssi !== undefined ? d.rssi : -100;
      var rSvg = getRssiInfo(rssiVal);
      var textEl = document.getElementById("net-rssi");
      if (textEl) {
        textEl.innerText = d.rssi !== undefined ? d.rssi + " dBm" : "-";
        textEl.style.color = ""; // Remove inline color
      }
      var iconEl = document.getElementById("net-rssi-icon");
      if (iconEl) {
        iconEl.innerHTML = rSvg;
        iconEl.style.color = ""; // Remove inline color
      }
      if (d.wifi === "client") {
        setVal("net-ip2-current", d.ip || "");
        setVal("net-gw-current", d.gateway || "");
        setVal("net-sn-current", d.subnet || "");
        setVal("net-dns-current", d.dns || "");
      }
      netToggleStatic(); // Trigger UI update based on new loaded current properties
    })
    .catch(function () { setEl("net-status", t("common.noConnection")); });
  loadSettings("settings_network", netInit, function (d) {
    var net = d.network || {};
    setVal("net-mode", net.wifiMode !== undefined ? net.wifiMode : 0);
    netToggleMode();
    setVal("net-apSSID", net.apSSID);
    setVal("net-apPass", net.apPassword || "");
    setVal("net-apIP", net.apIP || "");
    setVal("net-apGW", net.apGateway || "");
    setVal("net-apSN", net.apSubnet || "");
    setVal("net-cSSID", net.clientSSID);
    setVal("net-cPass", net.clientPassword || "");
    setChk("staticCheck", net.useStaticIP);
    _netStatic = { on: false, typed: null };
    setVal("net-ip2", net.staticIP || "0.0.0.0");
    setVal("net-gw", net.gateway || "0.0.0.0");
    setVal("net-sn", net.subnet || "0.0.0.0");
    setVal("net-dns", net.dns || "0.0.0.0");
    setVal("net-txPower", net.txPower || 0);
    netToggleStatic();
  });
}

function getRssiInfo(rssi) {
  var bars = 0,
    cls = "text-muted";
  if (rssi >= -50) {
    bars = 4;
    cls = "text-success";
  } else if (rssi >= -70) {
    bars = 3;
    cls = "text-primary";
  } else if (rssi >= -80) {
    bars = 2;
    cls = "text-warning";
  } else if (rssi >= -90) {
    bars = 1;
    cls = "text-danger";
  }

  var svg =
    '<svg width="16" height="14" viewBox="0 0 16 14" class="' +
    cls +
    '" fill="currentColor" style="vertical-align:middle">';
  svg +=
    '<rect x="0" y="10" width="3" height="4" rx="1" fill="' +
    (bars >= 1 ? "currentColor" : "#ccc") +
    '"/>';
  svg +=
    '<rect x="4" y="7" width="3" height="7" rx="1" fill="' +
    (bars >= 2 ? "currentColor" : "#ccc") +
    '"/>';
  svg +=
    '<rect x="8" y="4" width="3" height="10" rx="1" fill="' +
    (bars >= 3 ? "currentColor" : "#ccc") +
    '"/>';
  svg +=
    '<rect x="12" y="0" width="3" height="14" rx="1" fill="' +
    (bars >= 4 ? "currentColor" : "#ccc") +
    '"/>';
  svg += "</svg>";
  return svg;
}

// Matches original: function toggleMode()
function netToggleMode() {
  var m = getVal("net-mode");
  var ap = document.getElementById("apSection");
  var cl = document.getElementById("clientSection");
  if (ap) ap.style.display = m === "0" ? "block" : "none";
  if (cl) cl.style.display = m === "1" ? "block" : "none";
}

// Matches original: function toggleStatic()
var _netStatic = { on: false, typed: null };
function netToggleStatic() {
  var en =
    document.getElementById("staticCheck") &&
    document.getElementById("staticCheck").checked;

  // The boxes show the connection's own addresses while static is off, and
  // the static ones while it is on. This also runs when /api/status answers,
  // so addresses being typed are left alone, and those typed before static
  // was switched off come back when it is switched on again.
  var ids = ["net-ip2", "net-gw", "net-sn", "net-dns"];
  if (en && _netStatic.on) {
    // already on: the boxes are the reader's
  } else if (en) {
    var net = (CFG && CFG.network) || {};
    var saved = [net.staticIP, net.gateway, net.subnet, net.dns];
    var was = _netStatic.typed;
    // Nothing saved yet: keep the connection's addresses as a start.
    if (was || (saved[0] && saved[0] !== "0.0.0.0")) {
      ids.forEach(function (id, i) { setVal(id, was ? was[i] : saved[i] || "0.0.0.0"); });
    }
  } else {
    if (_netStatic.on) _netStatic.typed = ids.map(getVal);
    if (ST && ST.wifi === "client") {
      ids.forEach(function (id) { setVal(id, getVal(id + "-current")); });
    }
  }
  _netStatic.on = !!en;

  ids.forEach(function (id) {
    var el = document.getElementById(id);
    if (!el) return;
    el.disabled = !en;
    el.style.opacity = en ? "1" : "0.5";
    el.style.cursor = en ? "text" : "not-allowed";
  });
}

// Matches original: function scanWifi() / function checkScanResult()
function netScanWifi() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var list = document.getElementById("wifiList");
  if (!list) return;
  list.innerHTML = "<div class='list-item'>🔍 " + esc(t("settingsPages.netScanning")) + "</div>";
  list.style.display = "block";
  netScanRetries = 0;
  // /wifi_scan_start is behind requireMutatingAuth (CSRF), so it must be
  // called with a token — a plain GET 403s and the scan never starts (this
  // was the root cause of the perpetual "Scan failed").
  netScanKick(2000);
}
// Start a scan and look for its result after `wait` ms. A start that does not
// get through says so: the list used to stay on "Scanning…" for good.
function netScanKick(wait) {
  postWithCsrf("/wifi_scan_start", { method: "GET" }, 15000)
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      setTimeout(netCheckScan, wait);
    })
    .catch(netScanFailed);
}
function netScanFailed(e) {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var list = document.getElementById("wifiList");
  if (list) list.innerHTML = "<div class='list-item'>✗ " +
    esc(t("settingsPages.netScanFailed", { err: (e && e.message) || e })) + "</div>";
}
function netCheckScan() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  fetchWithTimeout("/wifi_scan_result", {}, 15000)
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    })
    .then(function (d) {
      var list = document.getElementById("wifiList");
      if (!list) return;
      if (d.scanning) {
        netScanRetries++;
        if (netScanRetries < 10) {
          list.innerHTML =
            "<div class='list-item'>🔍 " +
            esc(t("settingsPages.netScanningTries", { n: netScanRetries })) +
            "</div>";
          setTimeout(netCheckScan, 1000);
        } else list.innerHTML = "<div class='list-item'>⏱️ " + esc(t("settingsPages.netScanTimeout")) + "</div>";
      } else if (d.error) {
        // FAILED is common on the first poll (radio still settling after the
        // AP_STA switch). Re-kick the guarded start and keep polling within
        // the retry budget instead of dead-ending on the error.
        netScanRetries++;
        if (netScanRetries < 10) {
          list.innerHTML =
            "<div class='list-item'>🔍 " + esc(t("settingsPages.netScanningTries", { n: netScanRetries })) + "</div>";
          netScanKick(1200);
        } else {
          list.innerHTML = "";
          var errRow = document.createElement("div");
          errRow.className = "list-item";
          errRow.textContent = "✗ " + d.error;
          list.appendChild(errRow);
        }
      } else if (!d.networks || !d.networks.length) {
        list.innerHTML = "<div class='list-item'>📶 " + esc(t("settingsPages.netNoNetworksFound")) + "</div>";
      } else {
        // Build rows via DOM so SSID content is always text, never HTML.
        list.innerHTML = "";
        d.networks.forEach(function (n) {
          var row = document.createElement("div");
          row.className = "list-item";
          row.style.cursor = "pointer";
          row.appendChild(
            document.createTextNode((n.secure ? "🔒" : "📡") + " " + n.ssid + " ")
          );
          var rssi = document.createElement("small");
          rssi.className = "text-muted";
          rssi.textContent = "(" + n.rssi + " dBm)";
          row.appendChild(rssi);
          row.addEventListener("click", function () {
            var input = document.getElementById("net-cSSID");
            if (input) input.value = n.ssid;
            list.style.display = "none";
          });
          list.appendChild(row);
        });
      }
    })
    .catch(function (e) {
      var l = document.getElementById("wifiList");
      if (!l) return;
      l.innerHTML = "";
      var row = document.createElement("div");
      row.className = "list-item";
      row.textContent = "✗ " + t("settingsPages.errGeneric", { err: e });
      l.appendChild(row);
    });
}

// POST /api/modules/wifi/test → the server runs the probe in a worker task
// and responds 202 immediately, then we poll GET /api/modules/wifi/test for
// the result.  Keeps the async web server responsive for other clients.
var netTestPollTimer = null;
// The ssid/pass of the last test that connected — what lets a Save move the
// nodes (netSaveForm) without testing the same credentials a second time.
var netLastTestOk = null;
// A Collector that is a client itself has to leave its network to try another,
// so for some seconds nothing answers: that is part of a working test, and only
// NET_TEST_WAIT_MS without a result ends it.
var NET_TEST_WAIT_MS = 30000;
function netTestPoll(out, until, done) {
  if (!out) return done(false);
  var t = window.I18n ? I18n.t : function (k) { return k; };
  if (Date.now() > until) {
    out.textContent = "✗ " + t("settingsPages.netTestTimedOut");
    out.style.color = "var(--danger)";
    return done(false);
  }
  function again() {
    netTestPollTimer = setTimeout(function () { netTestPoll(out, until, done); }, 600);
  }
  fetchWithTimeout("/api/modules/wifi/test", {}, 5000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (d) {
      if (d.state === "success") {
        out.textContent = "✓ " + t("settingsPages.netTestConnected", { rssi: d.rssi, ip: d.ip });
        out.style.color = "var(--success)";
        done(true);
      } else if (d.state === "failed") {
        out.textContent = "✗ " + (d.error || t("settingsPages.netTestFailedToConnect"));
        out.style.color = "var(--danger)";
        done(false);
      } else if (d.state === "running") {
        again();
      } else {
        out.textContent = t("settingsPages.netTestResultExpired");
        out.style.color = "var(--text-muted)";
        done(false);
      }
    })
    .catch(function (e) {
      if (typeof e !== "number" || e === 503) return again();
      out.textContent = "✗ " + e;
      out.style.color = "var(--danger)";
      done(false);
    });
}
// Resolves true when the collector could join ssid/pass, false otherwise
// (the reason is already on screen in #net-testResult).
function netRunTest(ssid, pass) {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var out = document.getElementById("net-testResult");
  if (netTestPollTimer) { clearTimeout(netTestPollTimer); netTestPollTimer = null; }
  if (out) { out.textContent = "🧪 " + t("settingsPages.netTesting"); out.style.color = "var(--text-muted)"; }
  return new Promise(function (resolve) {
    function done(ok) {
      netLastTestOk = ok ? { ssid: ssid, pass: pass } : null;
      resolve(ok);
    }
    fetchWithTimeout("/api/modules/wifi/test", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ssid: ssid, password: pass })
    }, 30000)
      .then(function (r) { return r.json().then(function (d) { return { status: r.status, body: d }; }); })
      .then(function (resp) {
        if (!out) return done(false);
        if (resp.status === 202) {
          netTestPoll(out, Date.now() + NET_TEST_WAIT_MS, done);
        } else {
          out.textContent = "✗ " + (resp.body.error || t("settingsPages.netTestStartFailed"));
          out.style.color = "var(--danger)";
          done(false);
        }
      })
      .catch(function (e) {
        if (out) { out.textContent = "✗ " + e; out.style.color = "var(--danger)"; }
        done(false);
      });
  });
}
function netTestWifi() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var ssidEl = document.getElementById("net-cSSID");
  var passEl = document.getElementById("net-cPass");
  var out    = document.getElementById("net-testResult");
  var ssid   = ssidEl ? ssidEl.value.trim() : "";
  var pass   = passEl ? passEl.value        : "";
  if (!ssid) {
    if (out) { out.textContent = t("settingsPages.netEnterSsidFirst"); out.style.color = "var(--danger)"; }
    return;
  }
  netRunTest(ssid, pass);
}

// Save the Network form. Moving the collector to a DIFFERENT client network
// while it has nodes is not a plain save: the nodes would lose it and — the
// WiFi ones — never find it again. So that one case hands the new network to
// every node first (docs/NODE_CONFIG.md §4, POST /api/nodes/handover) and
// lets the collector switch once they have it; nodes.js draws the banner
// that follows it. Everything else, and a firmware without handover (404),
// saves and restarts exactly as it always has.
function netSaveForm(ev) {
  var form = ev.target;
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var cur = (CFG && CFG.network) || {};
  var ssid = (getVal("net-cSSID") || "").trim();
  var pass = getVal("net-cPass") || "";
  var url = form.getAttribute("data-save-url");
  var newNet = getVal("net-mode") === "1" && ssid && ssid !== (cur.clientSSID || "");
  if (!newNet || typeof ndHoCountNodes !== "function") return settingsSaveForm(ev);

  function plainSave() { settingsSave(null, url, form, true); }
  function fail(key) {
    showMsg("net-msg", "<div class='alert alert-error'>" + esc(t(key)) + "</div>", true);
  }

  ndHoCountNodes().then(function (n) {
    if (n === null) return fail("nodes.hoCountFailed");
    if (!n) return plainSave();
    // The nodes are about to be told to trust this network; it has to be
    // one the collector itself can join.
    var tested = netLastTestOk && netLastTestOk.ssid === ssid && netLastTestOk.pass === pass;
    return (tested ? Promise.resolve(true) : netRunTest(ssid, pass)).then(function (ok) {
      if (!ok) return fail("nodes.hoTestFirst");
      // The rest of the form rides along, so a static address meant for the
      // new network is applied with it rather than dropped.
      var fields = {};
      new FormData(form).forEach(function (v, k) { if (k !== "csrf") fields[k] = String(v); });
      return ndHoStart(ssid, pass, fields).then(function (res) {
        if (res.status === 404) return plainSave();
        if (res.status >= 400 || !res.body || res.body.ok === false) {
          showMsg("net-msg", "<div class='alert alert-error'>" +
            esc((res.body && (res.body.reason || res.body.error)) || t("nodes.hoFailed")) + "</div>", true);
          return;
        }
        showMsg("net-msg", "<div class='alert alert-success'>" + esc(t("nodes.hoStarted", { ssid: ssid, n: n })) + "</div>", true);
      });
    });
  }).catch(function () { fail("nodes.hoFailed"); });
}

// ============================================================================
// ══ SETTINGS: TIME ══
// ============================================================================
function timeInit() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  getStatus()
    .then(function (d) {
      ST = d;
      setEl("time-rtcTime", d.time || "--:--:--");
      timeDstPreview();
      setEl("time-boot", d.boot);
      var bak = document.getElementById("bootBak");
      if (bak) bak.textContent = "-";

      // RTC-present: show/hide hardware-only sections
      var rtcPresent = !!d.rtcPresent;
      var optCard = document.getElementById("rtcOptionsCard");
      if (optCard) optCard.style.display = rtcPresent ? "" : "none";
      var absentBanner = document.getElementById("rtcAbsentBanner");
      if (absentBanner) absentBanner.style.display = rtcPresent ? "none" : "";

      var status = document.getElementById("rtcStatus");
      if (status) {
        var src = d.timeSource || "unknown";
        if (src === "rtc") {
          status.className = "alert alert-success";
          status.innerHTML = "✓ " + esc(t("settingsPages.timeRtcSrc"));
        } else if (src === "ntp") {
          status.className = "alert alert-success";
          status.innerHTML = "✓ " + esc(t("settingsPages.timeNtpSrc"));
        } else {
          status.className = "alert alert-" + (rtcPresent ? "error" : "warning");
          status.innerHTML = rtcPresent
            ? "✗ " + esc(t("settingsPages.timeRtcErrorSrc"))
            : "⚠ " + esc(t("settingsPages.timeNotSetSrc"));
        }
      }
      var detail = document.getElementById("rtcDetail");
      if (detail) {
        if (rtcPresent) {
          detail.textContent = t("settingsPages.timeDetailProtectedRunning", {
            protected: d.rtcProtected ? t("settingsPages.timeYes") : t("settingsPages.timeNo"),
            running: d.rtcRunning ? t("settingsPages.timeYes") : t("settingsPages.timeNo"),
          });
        } else {
          detail.textContent = d.timeSource === "ntp"
            ? t("settingsPages.timeDetailSourceNtp")
            : t("settingsPages.timeDetailSourceNotSet");
        }
      }
      setChk("time-rtcProt", d.rtcProtected);
      var ntpSt = document.getElementById("ntpStatus");
      if (ntpSt) {
        ntpSt.className =
          d.wifi === "client" ? "alert alert-success" : "alert alert-warning";
        ntpSt.innerHTML =
          d.wifi === "client"
            ? "✓ " + esc(t("settingsPages.timeNtpWifiConnected"))
            : "⚠ " + esc(t("settingsPages.timeNtpNotConnected"));
      }
      var dateEl = document.getElementById("date");
      if (dateEl && !dateEl.value)
        dateEl.value = new Date().toISOString().slice(0, 10);
    })
    .catch(function () {});   // the settings' own read below reports it
  loadSettings("settings_time", timeInit, function (d) {
    var net = d.network || {};
    setVal("time-ntp", net.ntpServer || "pool.ntp.org");
    setVal("time-tz", net.timezone !== undefined ? net.timezone : 0);
    setVal("time-dst", net.dstRule !== undefined ? net.dstRule : 0);
    timeDstPreview();
    // The "Now:" line comes from /api/status, so refresh it once the
    // device has applied a newly saved zone or rule.
    var f = document.querySelector('form[data-save-url="/save_time"]');
    if (f && !f._dstHooked) {
      f._dstHooked = true;
      f.addEventListener("submit", function () {
        setTimeout(function () {
          getStatus({ maxAgeMs: 0 }).then(function (d) { ST = d; timeDstPreview(); });
        }, 1500);
      });
    }
  });
}

// The next change between winter and summer time under the rule and zone on
// the form (not yet saved), as a UTC Date, or null for a rule that has none.
// EU: last Sunday of March / October at 01:00 UTC. US: second Sunday of March
// at 02:00 standard time, first Sunday of November at 02:00 summer time.
function timeDstNext(rule, tz, now) {
  function nthSunday(y, m, n) {            // n = -1 for the last one
    if (n < 0) {
      var last = new Date(Date.UTC(y, m + 1, 0));
      return last.getUTCDate() - last.getUTCDay();
    }
    var first = new Date(Date.UTC(y, m, 1)).getUTCDay();
    return 1 + ((7 - first) % 7) + 7 * (n - 1);
  }
  var out = [];
  for (var y = now.getUTCFullYear(); y <= now.getUTCFullYear() + 1; y++) {
    if (rule === 0) {
      // 01:00 UTC, i.e. local 1+tz / 2+tz; the firmware holds those at 00:00
      // local for zones west of UTC-1 (PosixTz.h), and so does this.
      var on = Math.max(0, 1 + tz), off = Math.max(0, 2 + tz);
      out.push({ at: Date.UTC(y, 2, nthSunday(y, 2, -1), on - tz), summer: true });
      out.push({ at: Date.UTC(y, 9, nthSunday(y, 9, -1), off - tz - 1), summer: false });
    } else if (rule === 1) {
      out.push({ at: Date.UTC(y, 2, nthSunday(y, 2, 2), 2 - tz), summer: true });
      out.push({ at: Date.UTC(y, 10, nthSunday(y, 10, 1), 1 - tz), summer: false });
    }
  }
  for (var i = 0; i < out.length; i++) if (out[i].at > now.getTime()) return out[i];
  return null;
}

function timeDstPreview() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var el = document.getElementById("time-dst-info");
  if (!el) return;
  var rule = parseInt(getVal("time-dst"), 10) || 0;
  var tz = parseInt(getVal("time-tz"), 10) || 0;
  var parts = [];
  // What the collector is on right now (as saved), from /api/status.
  if (ST && ST.utcOffset !== undefined) {
    var h = ST.utcOffset / 3600;
    parts.push(t(ST.isDst ? "settingsPages.timeDstNowSummer" : "settingsPages.timeDstNowWinter",
      { off: (h >= 0 ? "+" : "") + h }));
  }
  var next = timeDstNext(rule, tz, new Date());
  if (next) {
    // The collector's clock just before the change, which is how the change
    // is announced: 03:00 in March, 04:00 in October for UTC+2.
    var local = new Date(next.at + (tz + (next.summer ? 0 : 1)) * 3600000);
    var p2 = function (n) { return (n < 10 ? "0" : "") + n; };
    var when = p2(local.getUTCDate()) + "." + p2(local.getUTCMonth() + 1) + "." +
      local.getUTCFullYear() + " " + p2(local.getUTCHours()) + ":" + p2(local.getUTCMinutes());
    parts.push(t(next.summer ? "settingsPages.timeDstNextSummer" : "settingsPages.timeDstNextWinter",
      { when: when }));
  }
  el.textContent = parts.join(" · ");
}

function timeSetManual(ev) {
  ev.preventDefault();
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var form = ev.target;
  var fd = new FormData(form);
  postWithCsrf("/set_time", { method: "POST", body: fd }, 30000)
    .then(function (r) {
      return r.json();
    })
    .then(function (d) {
      showMsg(
        "time-msg",
        d.ok
          ? "<div class='alert alert-success'>✓ " + esc(t("settingsPages.timeSetOk")) + "</div>"
          : "<div class='alert alert-error'>✗ " +
              esc(d.error || t("settingsPages.genericFailed")) +
              "</div>",
        true,
      );
      if (d.ok) timeInit();
    });
}

function timeSyncNTP(ev) {
  if (ev) ev.preventDefault();
  var t = window.I18n ? I18n.t : function (k) { return k; };
  showMsg(
    "time-msg",
    "<div class='alert alert-info'>" + esc(t("settingsPages.timeSyncingFromNtp")) + "</div>",
    true,
  );
  postWithCsrf("/sync_time", { method: "POST" }, 30000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (d) {
      if (!d.ok) {
        showMsg("time-msg",
          "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNtpSyncFailedToStart")) + "</div>",
          true);
        return;
      }
      // Server runs the sync on the main task (up to ~10 s). Poll the status
      // endpoint until result != 0.
      var attempts = 0;
      var poll = function () {
        attempts++;
        fetchWithTimeout("/api/time_sync_status", {}, 15000)
          .then(function (r2) { return r2.json(); })
          .then(function (s) {
            if (s.result === 1) {
              showMsg("time-msg",
                "<div class='alert alert-success'>✓ " + esc(t("settingsPages.timeSynced")) + "</div>",
                true);
              timeInit();
            } else if (s.result === -1) {
              showMsg("time-msg",
                "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNtpSyncFailed")) + "</div>",
                true);
            } else if (attempts < 30) {
              setTimeout(poll, 500);
            } else {
              showMsg("time-msg",
                "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNtpSyncTimedOut")) + "</div>",
                true);
            }
          })
          .catch(function () {
            if (attempts < 30) setTimeout(poll, 500);
          });
      };
      setTimeout(poll, 500);
    })
    .catch(function () {
      showMsg("time-msg",
        "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNetErrStartSync")) + "</div>",
        true);
    });
}

function timeRtcProtect(ev) {
  if (ev) ev.preventDefault();
  var fd = new FormData();
  var chk = document.getElementById("time-rtcProt");
  if (chk && chk.checked) fd.append("protect", "1");
  postWithCsrf("/rtc_protect", { method: "POST", body: fd }, 30000);
}
function timeFlushLogs() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  postWithCsrf("/flush_logs", { method: "POST" }, 30000)
    .then(function (r) { return r.json(); })
    .then(function (d) {
      showMsg(
        "time-msg",
        d.ok
          ? "<div class='alert alert-success'>✓ " + esc(t("settingsPages.timeLogFlushed")) + "</div>"
          : "<div class='alert alert-error'>✗ " + esc(d.error || t("settingsPages.timeFlushFailed")) + "</div>",
        true,
      );
    })
    .catch(function () {
      showMsg("time-msg",
        "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNetErrFlush")) + "</div>", true);
    });
}
function timeBackupBoot() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  postWithCsrf("/backup_bootcount", { method: "POST" }, 30000)
    .then(function (r) { return r.json(); })
    .then(function (d) {
      showMsg(
        "time-msg",
        d.ok
          ? "<div class='alert alert-success'>✓ " + esc(t("settingsPages.timeBootBackedUp")) + "</div>"
          : "<div class='alert alert-error'>✗ " + esc(d.error || t("settingsPages.timeBackupFailed")) + "</div>",
        true,
      );
    })
    .catch(function () {
      showMsg("time-msg",
        "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNetErrBackup")) + "</div>", true);
    });
}
function timeRestoreBoot() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  if (!confirm(t("settingsPages.confirmRestoreBoot"))) return;
  postWithCsrf("/restore_bootcount", { method: "POST" }, 30000)
    .then(function (r) {
      return r.json();
    })
    .then(function (d) {
      showMsg(
        "time-msg",
        d.ok
          ? "<div class='alert alert-success'>✓ " +
              esc(t("settingsPages.timeRestored", { old: d.old, "new": d["new"] })) +
              "</div>"
          : "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeRestoreFailed")) + "</div>",
        true,
      );
      if (d.ok) timeInit();
    })
    .catch(function () {
      showMsg("time-msg",
        "<div class='alert alert-error'>✗ " + esc(t("settingsPages.timeNetErrRestore")) + "</div>", true);
    });
}

// ============================================================================
// ══ SETTINGS: DATALOG ══
// ============================================================================
function dlInit() {
  // Post-Correction (PF↔FF) is a PLATFORM_LEGACY-only feature: it relies on
  // 2-button toilet event semantics that PLATFORM_HYBRID / CONTINUOUS don't
  // have. Hide the card outside legacy mode. ST.caps.platformMode is
  // populated by /api/status (cached in ST after the dashboard loads).
  // The sensor rows are the opposite: legacy mode runs no sensor pipeline.
  function _hidePcIfNotLegacy(mode) {
    var card = document.getElementById("dl-pcCard");
    if (card) card.style.display = (mode === 0) ? "" : "none";
    var sens = document.getElementById("dl-sensCard");
    if (sens) sens.style.display = (mode === 0) ? "none" : "";
  }
  if (ST && ST.caps && ST.caps.platformMode !== undefined) {
    _hidePcIfNotLegacy(ST.caps.platformMode);
    if (ST.time) _dlSetDeviceOffsetFromIso(ST.time);
  } else {
    getStatus()
    .then(function (s) {
        ST = s;
        _hidePcIfNotLegacy((s.caps && s.caps.platformMode) || 0);
        if (s.time) _dlSetDeviceOffsetFromIso(s.time);
        dlUpdatePreview();
      })
      .catch(function () { /* leave card visible if status unreachable */ });
  }

  loadSettings("settings_datalog", dlInit, function (cfg) {
    // Without the list the current log file is unknown, and saving would
    // send none: that is a failed load too.
    return dlLoadFiles().then(function (d) {
      if (!d) throw new Error("no file list");
      _dlFill(cfg, d);
    });
  });
}

// The storage the data log is written to, as /api/filelist and /delete name it.
function _dlStorage() {
  return CFG && CFG.hardware && +CFG.hardware.storageType === 1 ? "sdcard" : "internal";
}

function _dlFill(cfg, d) {
  var sel = document.getElementById("curFile");
  if (!sel) return;
  sel.innerHTML = "";
  var curFile = d.currentFile || "";
  (d.files || []).forEach(function (f) {
    var opt = document.createElement("option");
    opt.value = f.path;
    opt.textContent = f.path;
    sel.appendChild(opt);
  });
  var dl = cfg.datalog || {};
  if (curFile) sel.value = curFile;
  setVal("dl-prefix", dl.prefix || "datalog");
  setVal("dl-folder", dl.folder || "");
  setChk("dl-tsFile", dl.timestampFilename || false);
  setChk("dl-devId",  dl.includeDeviceId || false);
  setVal("dl-rotation", dl.rotation !== undefined ? dl.rotation : 0);
  var msGrp = document.getElementById("maxSizeGroup");
  if (msGrp) msGrp.style.display = dl.rotation == 4 ? "block" : "none";
  setVal("dl-maxSize", dl.maxSizeKB || 500);
  setVal("dl-maxEntries", dl.maxEntries || 10000);
  setVal("dl-date", dl.dateFormat !== undefined ? dl.dateFormat : 1);
  setVal("dl-time", dl.timeFormat !== undefined ? dl.timeFormat : 0);
  setVal("dl-end", dl.endFormat !== undefined ? dl.endFormat : 0);
  setChk("dl-boot", !!dl.includeBootCount);
  setVal("dl-vol", dl.volumeFormat !== undefined ? dl.volumeFormat : 0);
  setChk("dl-extra", !!dl.includeExtraPresses);
  setChk("dl-pcEnabled", dl.postCorrectionEnabled);
  var pcF = document.getElementById("pcFields");
  if (pcF)
    pcF.style.display = dl.postCorrectionEnabled ? "block" : "none";
  setVal("dl-pfff", dl.pfToFfThreshold);
  setVal("dl-ffpf", dl.ffToPfThreshold);
  setVal("dl-hold", dl.manualPressThresholdMs);
  // Only what this device can log: Volume with a flowmeter, FF/PF
  // with a button pin (the firmware leaves the rest out anyway).
  var av = dl.avail || { volume: true, ff: true, pf: true };
  _dlAvail = av;
  var vf = document.getElementById("dl-volField");
  if (vf) vf.style.display = av.volume ? "" : "none";
  var ew = document.getElementById("dl-extraWrap");
  if (ew) ew.style.display = (av.ff || av.pf) ? "" : "none";
  var lg = cfg.logger || {};
  setChk("dl-sensOn", lg.csvLoggingEnabled === undefined ? true : lg.csvLoggingEnabled);
  setVal("dl-aggSec", lg.aggregationIntervalSec || 60);
  var sc = dl.sensorCols || { auto: true, cols: [] };
  setChk("dl-colsAuto", sc.auto !== false);
  var build = function (sensors) { _dlSensors = sensors; dlColsBuild(sc, sensors); };
  (typeof getSensors === "function" ? getSensors({ maxAgeMs: 0 }) : Promise.resolve(null))
    .then(function (d) { build((d && d.sensors) || []); })
    .catch(function () { build([]); });
  dlUpdatePreview();
}

// Draws the list of log files; resolves with the device's answer, or null.
function dlLoadFiles() {
  var el = document.getElementById("dl-files");
  if (!el) return Promise.resolve(null);
  var st = _dlStorage();
  return fetchWithTimeout("/api/filelist?filter=log&recursive=1&storage=" + st, {}, 15000)
    .then(function (r) {
      return r.ok ? r.json() : Promise.reject(new Error("HTTP " + r.status));
    })
    .then(function (d) {
      var files = d.files || [],
        curFile = d.currentFile || "";
      if (!files.length) {
        var t0 = window.I18n ? I18n.t : function (k) { return k; };
        el.innerHTML = "<div class='list-item text-muted'>" + esc(t0("settingsPages.dlNoLogFiles")) + "</div>";
        return d;
      }
      var html = "";
      files.forEach(function (f) {
        var isCur = f.path === curFile;
        html +=
          "<div class='list-item'><span>" +
          (isCur ? "<strong class='text-success'>✓ " : "") +
          esc(f.path) +
          ' <small class="text-muted">(' +
          fmtBytes(f.size) +
          ")</small>" +
          (isCur ? "</strong>" : "") +
          "</span><span class='btn-group'>" +
          "<a href='/download?file=" +
          encodeURIComponent(f.path) +
          "&storage=" + st +
          "' class='btn'>📥</a>";
        if (!isCur) {
          html +=
            ' <button data-click="dlDeleteFile" data-args="' +
            esc(JSON.stringify([f.path, st])) +
            '" class=\'btn warn\'>🗑️</button>';
        }
        html += "</span></div>";
      });
      el.innerHTML = html;
      return d;
    })
    .catch(function (e) {
      var t0 = window.I18n ? I18n.t : function (k) { return k; };
      el.innerHTML = "<div class='list-item text-danger'>" + esc(t0("settingsPages.errGeneric", { err: e.message })) + "</div>";
      return null;
    });
}

// `storage` is the one the list was read from.
function dlDeleteFile(path, storage) {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  if (!confirm(t("settingsPages.confirmDeleteFile", { path: path }))) return;
  getCsrfToken().then(function (token) {
    fetchWithTimeout(
      "/delete?path=" + encodeURIComponent(path) + "&storage=" + storage + "&csrf=" + encodeURIComponent(token),
      { method: "POST" },
      30000
    ).then(writeAnswer).then(function () {
      showToast(t("settingsPages.fileDeleted"), path, "ok");
      dlLoadFiles();
    }).catch(function (err) {
      showToast(t("settingsPages.deleteFailed"), (err && err.message) || t("settingsPages.networkError"), "err");
    });
  }).catch(function () {
    showToast(t("settingsPages.deleteFailed"), t("settingsPages.couldNotGetCsrf"), "err");
  });
}

// Offset (ms) between device RTC and browser clock; applied so the preview
// renders in *device* time, not browser-local time. Captured once per
// dlInit() from /api/status -> caps/runtime "time". Falls back to 0 (use
// browser clock) if the device clock isn't reachable or parseable.
var _dlDeviceOffsetMs = 0;
function _dlSetDeviceOffsetFromIso(iso) {
  // Server emits "YYYY-MM-DD HH:MM:SS" (RtcManager getRtcDateTimeString).
  if (!iso || typeof iso !== "string") return;
  var m = iso.match(/^(\d{4})-(\d{2})-(\d{2})[ T](\d{2}):(\d{2}):(\d{2})$/);
  if (!m) return;
  // Treat as local (RTC doesn't carry tz); compare against the same scale.
  var dev = new Date(+m[1], +m[2]-1, +m[3], +m[4], +m[5], +m[6]).getTime();
  _dlDeviceOffsetMs = dev - Date.now();
}

// ── Sensor columns ──────────────────────────────────────────────────────────
// Every metric the log knows of (saved list first, in file order), then the
// metrics of enabled sensors it has not seen yet. Each one is logged or off;
// the firmware logs at most 24.
var _dlCols = [];
var _dlSensors = [];
var _dlAvail = { volume: true, ff: true, pf: true };
var DL_MAX_COLS = 24;

// A name as the firmware keeps it: cut to `max` UTF-8 bytes on a whole
// letter (utils/Utf8Clip.h). 16 and 15 are DatalogCol's sensor[17] and
// metric[16] (storage/Datalog.h): change them together. Matching on the full
// name added "Външен сензор" again on every load next to the saved
// "Външен с", and the list filled up with copies.
function dlClip(s, max) {
  var n = 0, i = 0;
  s = String(s || "");
  while (i < s.length) {
    var c = s.codePointAt(i), b = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (n + b > max) break;
    n += b;
    i += c > 0xFFFF ? 2 : 1;
  }
  return s.slice(0, i).replace(/\uFFFD+$/, "");
}
function dlColKey(s, m) { return dlClip(s, 16) + "\u0001" + dlClip(m, 15); }

function dlColsBuild(saved, sensors) {
  var list = [], seen = {};
  (saved.cols || []).forEach(function (c) {
    var k = dlColKey(c.s, c.m);
    if (seen[k]) return;
    seen[k] = 1;
    list.push({ s: c.s, m: c.m, l: c.l || "", on: !c.off, a: DATALOG_AGGS.indexOf(c.a) >= 0 ? c.a : "avg" });
  });
  (sensors || []).forEach(function (sn) {
    if (!sn || !sn.enabled) return;
    (sn.metrics || []).forEach(function (m) {
      var k = dlColKey(sn.id, m);
      if (seen[k]) return;
      seen[k] = 1;
      list.push({ s: sn.id, m: m, l: "", on: saved.auto !== false, a: "avg" });
    });
  });
  _dlCols = list;
  dlColsRender();
  // Only a page that has shown the table sends it; one that could not load
  // it leaves the saved list alone.
  var h = document.getElementById("dl-colsJson");
  if (h) h.name = "cols";
  dlColsChanged();
}

// Starts the list again from the sensors enabled now, dropping columns of
// sensors that are gone or renamed. Takes effect on Save; the new header
// starts a new log file, the old one keeps its rows.
function dlColsReset() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  // Nothing to rebuild from (the sensor list did not load): leave the list.
  if (!_dlSensors.length) {
    showMsg("dl-msg", "<div class='alert alert-error'>✗ " + esc(t("settingsPages.dlColsResetNoSensors")) + "</div>", true);
    return;
  }
  if (!window.confirm(t("settingsPages.dlColsResetConfirm"))) return;
  var auto = document.getElementById("dl-colsAuto");
  dlColsBuild({ auto: !auto || auto.checked, cols: [] }, _dlSensors);
  showMsg("dl-msg", "<div class='alert alert-warning'>" + esc(t("settingsPages.dlColsResetDone")) + "</div>", true);
}

function dlColsRender() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var el = document.getElementById("dl-cols");
  if (!el) return;
  el.innerHTML = "";
  if (!_dlCols.length) {
    el.textContent = t("settingsPages.dlColsNone");
    return;
  }
  var tbl = document.createElement("table");
  tbl.className = "table";
  tbl.style.width = "100%";
  _dlCols.forEach(function (c) {
    var tr = document.createElement("tr");
    var td1 = document.createElement("td");
    var lab = document.createElement("label");
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.checked = c.on;
    cb.addEventListener("change", function () { c.on = cb.checked; dlColsChanged(); });
    lab.appendChild(cb);
    lab.appendChild(document.createTextNode(" " + c.s + " \u00b7 " + c.m));
    td1.appendChild(lab);
    var td2 = document.createElement("td");
    var inp = document.createElement("input");
    inp.className = "input";
    inp.maxLength = 23;
    inp.value = c.l;
    inp.placeholder = c.s + "_" + c.m;
    inp.setAttribute("aria-label", t("settingsPages.dlColLabel"));
    // '[' and ']' as the firmware writes them: a column's mode follows its
    // label in the header as "[max]" (dlFormatHeader).
    inp.addEventListener("input", function () { c.l = inp.value.replace(/[|\r\n\[\]]/g, "_"); dlColsChanged(); });
    td2.appendChild(inp);
    var td3 = document.createElement("td");
    var sel = document.createElement("select");
    sel.className = "input";
    sel.setAttribute("aria-label", t("settingsPages.dlColAgg"));
    sel.title = t("settingsPages.dlColAggHint");
    DATALOG_AGGS.forEach(function (a) {
      var o = document.createElement("option");
      o.value = a;
      o.textContent = datalogAggLabel(a);
      sel.appendChild(o);
    });
    sel.value = c.a || "avg";
    sel.addEventListener("change", function () { c.a = sel.value; dlColsChanged(); });
    td3.appendChild(sel);
    tr.appendChild(td1);
    tr.appendChild(td2);
    tr.appendChild(td3);
    tbl.appendChild(tr);
  });
  el.appendChild(tbl);
  var hint = document.createElement("p");
  hint.className = "hint";
  hint.id = "dl-colsCount";
  el.appendChild(hint);
}

function dlColsChanged() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var on = _dlCols.filter(function (c) { return c.on; }).length;
  var hint = document.getElementById("dl-colsCount");
  if (hint) {
    hint.textContent = t("settingsPages.dlColsCount", { n: on, max: DL_MAX_COLS });
    hint.style.color = on > DL_MAX_COLS ? "var(--danger, #e74c3c)" : "";
  }
  var auto = document.getElementById("dl-colsAuto");
  var h = document.getElementById("dl-colsJson");
  if (h) h.value = JSON.stringify({
    auto: !!(auto && auto.checked),
    cols: _dlCols.map(function (c) {
      var o = { s: c.s, m: c.m, l: c.l };
      if (!c.on) o.off = true;
      if (c.a && c.a !== "avg") o.a = c.a;
      return o;
    }),
  });
  dlUpdatePreview();
}

// Matches original: function updatePreview() — now the header line, a button
// row (with a flowmeter or buttons) and a sensor row, as the firmware writes
// them (src/storage/DatalogFormat.cpp).
function dlUpdatePreview() {
  var d = new Date(Date.now() + _dlDeviceOffsetMs);
  var df = getVal("dl-date"),
    tf = getVal("dl-time"),
    ef = getVal("dl-end"),
    vf = getVal("dl-vol");
  var dd = String(d.getDate()).padStart(2, "0"),
    mm = String(d.getMonth() + 1).padStart(2, "0"),
    yy = d.getFullYear();
  var hh = String(d.getHours()).padStart(2, "0"),
    mi = String(d.getMinutes()).padStart(2, "0"),
    ss = String(d.getSeconds()).padStart(2, "0");
  var date = df === "1" ? dd + "/" + mm + "/" + yy
           : df === "2" ? mm + "/" + dd + "/" + yy
           : df === "3" ? yy + "-" + mm + "-" + dd
           : df === "4" ? dd + "." + mm + "." + yy : null;
  var tStr;
  if (tf === "0") tStr = hh + ":" + mi + ":" + ss;
  else if (tf === "1") tStr = hh + ":" + mi;
  else tStr = (d.getHours() % 12 || 12) + ":" + mi + ":" + ss + (d.getHours() < 12 ? "AM" : "PM");

  var chk = function (id) { var e = document.getElementById(id); return !!(e && e.checked); };
  var boot = chk("dl-boot"), extra = chk("dl-extra");
  var hasVol = _dlAvail.volume && vf !== "3";
  var hasFF = _dlAvail.ff && extra, hasPF = _dlAvail.pf && extra;
  var cols = chk("dl-sensOn") ? _dlCols.filter(function (c) { return c.on; }).slice(0, DL_MAX_COLS) : [];

  var head = [], ev = [], tm = [];
  if (date !== null) { head.push("Date"); ev.push(date); tm.push(date); }
  head.push("Start"); ev.push(tStr); tm.push(tStr);
  if (ef !== "2") {
    head.push(ef === "1" ? "Duration" : "End");
    ev.push(ef === "1" ? "45s" : tStr);
    tm.push(ef === "1" ? (getVal("dl-aggSec") || 60) + "s" : tStr);
  }
  if (boot) { head.push("Boot"); ev.push("#:1234"); tm.push("#:1234"); }
  head.push("Trigger"); ev.push("FF_BTN"); tm.push("TIMER");
  if (hasVol) {
    head.push("Volume");
    ev.push(vf === "0" ? "L:2,50" : vf === "1" ? "L:2.50" : "2.50");
    tm.push("");
  }
  if (hasFF) { head.push("FF"); ev.push("FF0"); tm.push(""); }
  if (hasPF) { head.push("PF"); ev.push("PF1"); tm.push(""); }
  cols.forEach(function (c, i) {
    // With its mode when it is not averaged, as dlFormatHeader() writes it.
    head.push((c.l || c.s + "_" + c.m).replace(/[\[\]]/g, "_") +
              (c.a && c.a !== "avg" ? "[" + c.a + "]" : ""));
    tm.push(String(Math.round((20 + i * 1.7) * 10) / 10));
  });
  var lines = [head.join("|")];
  if (hasVol || hasFF || hasPF) lines.push(ev.join("|"));
  if (cols.length) lines.push(tm.join("|"));
  setEl("dl-preview", lines.join("\n"));
}

// ============================================================================
// ══ SETTINGS: IMPORT / EXPORT ══
// ============================================================================
function settingsImport() {
  var file = document.getElementById("importFile");
  if (!file || !file.files.length) return;
  var fd = new FormData();
  fd.append("settings", file.files[0]);
  var prog = document.getElementById("importProg"),
    bar = document.getElementById("importBar"),
    pct = document.getElementById("importPct");
  if (prog) prog.style.display = "block";
  var xhr = new XMLHttpRequest();
  xhr.upload.onprogress = function (ev) {
    if (ev.lengthComputable) {
      var p = Math.round((ev.loaded / ev.total) * 100);
      if (bar) bar.style.width = p + "%";
      if (pct) pct.textContent = p + "%";
    }
  };
  xhr.onload = function () {
    var t = window.I18n ? I18n.t : function (k) { return k; };
    if (xhr.status === 200) {
      showToast(t("settingsPages.settingsImported"), "success");
      location.reload();
    } else {
      showToast(t("settingsPages.importFailedWith", { err: xhr.responseText }), "error");
      if (prog) prog.style.display = "none";
    }
  };
  xhr.onerror = function () {
    var t = window.I18n ? I18n.t : function (k) { return k; };
    showToast(t("settingsPages.importFailed"), "error");
    if (prog) prog.style.display = "none";
  };
  // /import_settings is CSRF-gated — include the token (accepted as a form
  // field) so the import isn't rejected with 403.
  getCsrfToken().then(function (token) {
    if (token) fd.append("csrf", token);
    xhr.open("POST", "/import_settings");
    xhr.send(fd);
  });
}

// ============================================================================
// ══ OTA UPDATE ══
// ============================================================================
function otaInit() {
  if (!window.crypto || !window.crypto.subtle) {
    var warn = document.getElementById("ota-subtle-warn");
    if (!warn) {
      var t = window.I18n ? I18n.t : function (k) { return k; };
      warn = document.createElement("p");
      warn.id = "ota-subtle-warn";
      warn.style.cssText = "color:#b45309;background:#fef3c7;padding:8px 12px;" +
                           "border-radius:4px;margin:8px 0;font-size:.875rem";
      warn.textContent = "⚠ " + t("settingsOta.subtleUnavailable");
      var btn = document.getElementById("otaUploadBtn");
      if (btn && btn.parentNode) btn.parentNode.insertBefore(warn, btn);
    }
  }
  getStatus()
    .then(function (d) {
      ST = d;
      setEl("ota-currentVer", d.version || "--");
      setEl("fwDevice", d.chip || "--");
      setEl("fwHeap", fmtBytes(d.heap));
      setEl("fwStorage", fmtBytes(d.freeSketch));
    });
}


function otaFileSelected() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var fileInput = document.getElementById("fwFile");
  var uploadBtn = document.getElementById("otaUploadBtn");
  var fileInfo = document.getElementById("otaFileInfo");
  var dropzone = fileInput && fileInput.closest(".dropzone");
  var file = fileInput.files[0];

  if (!file) {
    uploadBtn.disabled = true;
    if (fileInfo) fileInfo.textContent = "";
    if (dropzone) dropzone.classList.remove("has-file");
    return;
  }

  var errors = [];
  if (!file.name.toLowerCase().endsWith(".bin"))
    errors.push(t("settingsOta.errMustBeBin"));
  if (file.size < 10000) errors.push(t("settingsOta.errTooSmall"));

  if (errors.length > 0) {
    if (fileInfo) fileInfo.innerHTML =
      '<span style="color:var(--err)">' + errors.map(esc).join("<br>") + "</span>";
    if (dropzone) dropzone.classList.add("has-file");
    uploadBtn.disabled = true;
    return;
  }

  var reader = new FileReader();
  reader.onload = function (e) {
    var arr = new Uint8Array(e.target.result);
    if (arr[0] !== 0xe9) {
      if (fileInfo) fileInfo.innerHTML =
        '<span style="color:var(--err)">' + esc(t("settingsOta.errInvalidMagic")) + '</span>';
      if (dropzone) dropzone.classList.add("has-file");
      uploadBtn.disabled = true;
      return;
    }
    if (fileInfo) fileInfo.textContent =
      file.name + " (" + Math.round(file.size / 1024) + " KB)";
    if (dropzone) dropzone.classList.add("has-file");
    uploadBtn.disabled = false;
  };
  reader.readAsArrayBuffer(file.slice(0, 4));
}

// otaShowPopup — `icon` may be a Lucide icon name (e.g. "cloud-upload",
// "check", "x", "alert-triangle") OR a literal emoji string for backward
// compat with older callsites.  Lucide names are detected via the global
// Icons module; anything else is rendered as text.
function otaShowPopup(icon, title, msg, showProgress, showClose) {
  var p = document.getElementById("popup");
  if (p) p.style.display = "flex";
  var iconEl = document.getElementById("popupIcon");
  if (iconEl) {
    if (window.Icons && Icons.svg && Icons.svg(icon)) {
      iconEl.innerHTML = Icons.svg(icon);
      iconEl.style.fontSize = "0";   // collapse the emoji-sized line-height
    } else {
      iconEl.textContent = icon;
      iconEl.style.fontSize = "";
    }
  }
  setEl("popupTitle", title);
  var elMsg = document.getElementById("popupMsg");
  if (elMsg) elMsg.innerHTML = msg;
  var elProg = document.getElementById("popupProgress");
  if (elProg) elProg.style.display = showProgress ? "block" : "none";
  var elClose = document.getElementById("popupClose");
  if (elClose) elClose.style.display = showClose ? "inline-block" : "none";
}

function otaUpdatePopupProgress(pct, text) {
  var bar = document.getElementById("popupBar");
  if (bar) bar.style.width = pct + "%";
  setEl("popupCounter", text);
}

// Pass 5 5.6 — client-side SHA-256 of the selected .bin so the firmware
// can verify the image before committing.  Returns "" when SubtleCrypto
// is unavailable (HTTP context, very old browser); the server treats an
// empty/missing param as "verification not requested".
function _otaSha256(file) {
  return new Promise(function (resolve) {
    if (!window.crypto || !window.crypto.subtle) { resolve(""); return; }
    var rd = new FileReader();
    rd.onload = function (e) {
      window.crypto.subtle.digest("SHA-256", e.target.result).then(function (buf) {
        var arr = new Uint8Array(buf);
        var hex = "";
        for (var i = 0; i < arr.length; i++) {
          hex += ("0" + arr[i].toString(16)).slice(-2);
        }
        resolve(hex);
      }).catch(function () { resolve(""); });
    };
    rd.onerror = function () { resolve(""); };
    rd.readAsArrayBuffer(file);
  });
}

function otaUpload() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var fileInput = document.getElementById("fwFile");
  var uploadBtn = document.getElementById("otaUploadBtn");
  var progressDiv = document.getElementById("otaProgress");
  var progressBar = document.getElementById("otaProgressBar");
  var progressText = document.getElementById("otaProgressText");

  if (!fileInput || !fileInput.files.length) return;
  var file = fileInput.files[0];

  uploadBtn.disabled = true;
  fileInput.disabled = true;
  otaShowPopup(
    "cpu",
    t("settingsOta.hashingTitle"),
    t("settingsOta.hashingMsg"),
    true,
    false,
  );

  // Compute the hash first, then start the actual upload with the digest
  // appended as a query param.  HTTP context (no SubtleCrypto) yields ""
  // and we fall back to the no-verification path the server already handles.
  _otaSha256(file).then(function (sha) {
    otaShowPopup(
      "cloud-upload",
      t("settingsOta.uploadingTitle"),
      sha
        ? t("settingsOta.uploadingMsgHashed")
        : t("settingsOta.uploadingMsgNoHash"),
      true,
      false,
    );

    if (progressDiv) progressDiv.style.display = "block";

    var xhr = new XMLHttpRequest();

  // WHY THERE IS NO xhr.timeout HERE.
  //
  // It used to be a flat 120 s on the whole request, which is a bet that a
  // 1.3 MB image always transfers in two minutes. On a weak AP it does not,
  // and losing that bet was expensive twice over: the user saw a timeout on
  // an upload that was working, and the abort left the device's OTA partition
  // open, so the next attempt failed too (see the ~OtaCtx note in
  // src/web/WebServer.cpp). The firmware now releases the partition on an
  // abort, but the better answer is not to abort a healthy upload at all.
  //
  // What matters is not how long the transfer takes but whether it is still
  // moving, so the watchdog is re-armed by every progress event and only
  // fires when nothing has moved for a while. After the last byte is sent
  // there are no more progress events — the device is verifying and writing
  // flash — so that phase gets its own, longer window.
  var OTA_IDLE_MS = 45000;
  var OTA_FLASH_MS = 120000;
  var otaWatchdog = null;
  var otaGaveUp = false;
  function otaClearWatchdog() {
    if (otaWatchdog) {
      clearTimeout(otaWatchdog);
      otaWatchdog = null;
    }
  }
  function otaArmWatchdog(ms, title, detail) {
    otaClearWatchdog();
    otaWatchdog = setTimeout(function () {
      otaWatchdog = null;
      otaGaveUp = true;
      // abort() raises onabort, not ontimeout, and cancels onload — so the
      // popup and the re-enable have to happen here.
      xhr.abort();
      if (progressDiv) progressDiv.style.display = "none";
      otaShowPopup("alert-triangle", title, detail, false, true);
      uploadBtn.disabled = false;
      fileInput.disabled = false;
    }, ms);
  }

  xhr.upload.onprogress = function (e) {
    // Still moving: the stall clock starts again from here.
    otaArmWatchdog(
      OTA_IDLE_MS,
      t("settingsOta.uploadStalledTitle"),
      t("settingsOta.uploadStalledMsg"),
    );
    if (e.lengthComputable) {
      var pct = Math.round((e.loaded / e.total) * 100);
      if (progressBar) progressBar.style.width = pct + "%";
      if (progressText) progressText.textContent = t("settingsOta.uploadingTitle");
      var progressPct = document.getElementById("otaProgressPct");
      if (progressPct) progressPct.textContent = pct + "%";
      otaUpdatePopupProgress(
        pct,
        Math.round(e.loaded / 1024) +
          " / " +
          Math.round(e.total / 1024) +
          " KB",
      );
    }
  };
  // Once the upload byte stream is fully on the device, the server still
  // needs ~5 s to verify + write flash before xhr.onload fires.  Surface
  // that phase explicitly so users don't think the UI froze.
  xhr.upload.onload = function () {
    // Every byte is on the device; from here it answers when it has finished
    // verifying and flashing, with no progress events in between.
    otaArmWatchdog(
      OTA_FLASH_MS,
      t("settingsOta.noAnswerTitle"),
      t("settingsOta.noAnswerMsg"),
    );
    otaShowPopup(
      "cpu",
      t("settingsOta.verifyingTitle"),
      t("settingsOta.verifyingMsg"),
      true,
      false,
    );
    otaUpdatePopupProgress(100, t("settingsOta.flashingLabel"));
  };
  xhr.onload = function () {
    otaClearWatchdog();
    if (progressDiv) progressDiv.style.display = "none";

    if (xhr.status === 200) {
      try {
        var resp = JSON.parse(xhr.responseText);
        if (resp.success) {
          var seconds = 5;
          var tick = function () {
            otaShowPopup(
              "check",
              t("settingsOta.updateCompleteTitle"),
              t("settingsOta.redirectingMsg", { sec: seconds }),
              true,
              false,
            );
            otaUpdatePopupProgress((5 - seconds) * 20, "");
            if (seconds <= 0) {
              window.location.href = "/";
              window.location.reload();
            } else {
              seconds--;
              setTimeout(tick, 1000);
            }
          };
          tick();
        } else {
          otaShowPopup(
            "alert-triangle",
            t("settingsOta.updateFailedTitle"),
            esc(resp.message || t("settingsOta.unknownError")),
            false,
            true,
          );
          uploadBtn.disabled = false;
          fileInput.disabled = false;
        }
      } catch (e) {
        // Failsafe if not JSON
        var seconds = 5;
        var tick = function () {
          otaShowPopup(
            "check",
            t("settingsOta.updateSentTitle"),
            t("settingsOta.restartingMsg", { sec: seconds }),
            true,
            false,
          );
          otaUpdatePopupProgress((5 - seconds) * 20, "");
          if (seconds <= 0) {
            window.location.href = "/";
            window.location.reload();
          } else {
            seconds--;
            setTimeout(tick, 1000);
          }
        };
        tick();
      }
    } else {
      otaShowPopup(
        "alert-triangle",
        t("settingsOta.uploadErrorTitle"),
        t("settingsOta.serverReturned", { status: esc(xhr.statusText) }),
        false,
        true,
      );
      uploadBtn.disabled = false;
      fileInput.disabled = false;
    }
  };
  xhr.onerror = function () {
    otaClearWatchdog();
    if (otaGaveUp) return;   // the watchdog already reported and re-enabled
    if (progressDiv) progressDiv.style.display = "none";
    otaShowPopup(
      "alert-triangle",
      t("settingsOta.connectionErrorTitle"),
      t("settingsOta.connectionErrorMsg"),
      false,
      true,
    );
    uploadBtn.disabled = false;
    fileInput.disabled = false;
  };
  xhr.onabort = otaClearWatchdog;

    var formData = new FormData();
    formData.append("firmware", file);
    // /do_update is CSRF-gated (token read from the query string) — append it
    // alongside sha256 so the OTA isn't rejected with 403.
    getCsrfToken().then(function (token) {
      var qs = [];
      if (sha)   qs.push("sha256=" + encodeURIComponent(sha));
      if (token) qs.push("csrf=" + encodeURIComponent(token));
      xhr.open("POST", "/do_update" + (qs.length ? "?" + qs.join("&") : ""));
      // Deliberately no xhr.timeout: the stall watchdog above replaces it.
      // Armed before send() so a connection that never gets going is still
      // caught — the first progress event re-arms it.
      otaArmWatchdog(
        OTA_IDLE_MS,
        t("settingsOta.uploadStalledTitle"),
        t("settingsOta.uploadStalledMsg"),
      );
      xhr.send(formData);
    });
  });   // end _otaSha256().then
}

// Set the active log file to whatever the #curFile dropdown selected.
// Decoupled from /save_datalog so switching the active file doesn't
// silently re-submit (and clamp) every format/rotation field.
function dlSwitchFile() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var sel = document.getElementById("curFile");
  if (!sel || !sel.value) {
    showMsg("dl-msg", "<div class='alert alert-error'>✗ " + esc(t("settingsPages.dlSelectFileFirst")) + "</div>", true);
    return;
  }
  var path = sel.value;
  getCsrfToken().then(function (token) {
    var fd = new FormData();
    fd.append("path", path);
    if (token) fd.append("csrf", token);
    fetchWithTimeout("/api/datalog/switch", { method: "POST", body: fd }, 15000)
      .then(function (r) { return r.json(); })
      .then(function (resp) {
        if (resp.ok) {
          showMsg("dl-msg",
            "<div class='alert alert-success'>✓ " + esc(t("settingsPages.dlSwitchedActiveFile", { path: path })) + "</div>", true);
          dlLoadFiles();
        } else {
          showMsg("dl-msg",
            "<div class='alert alert-error'>✗ " + esc(resp.error || t("settingsPages.dlSwitchFailed")) + "</div>", true);
        }
      })
      .catch(function () {
        showMsg("dl-msg", "<div class='alert alert-error'>✗ " + esc(t("settingsPages.networkError")) + "</div>", true);
      });
  });
}

// Create a new log file from the Filename card values and switch to it.
// Doesn't persist any other datalog field; the user is expected to have
// hit Save before Create if they edited prefix/folder/flags.
function dlCreateFile() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var prefix = getVal("dl-prefix") || "";
  if (!prefix) {
    showMsg("dl-msg", "<div class='alert alert-error'>✗ " + esc(t("settingsPages.dlPrefixRequired")) + "</div>", true);
    return;
  }
  getCsrfToken().then(function (token) {
    var fd = new FormData();
    fd.append("prefix", prefix);
    fd.append("folder", getVal("dl-folder") || "");
    if (document.getElementById("dl-tsFile") && document.getElementById("dl-tsFile").checked)
      fd.append("timestampFilename", "1");
    if (document.getElementById("dl-devId") && document.getElementById("dl-devId").checked)
      fd.append("includeDeviceId", "1");
    if (token) fd.append("csrf", token);
    fetchWithTimeout("/api/datalog/create", { method: "POST", body: fd }, 15000)
      .then(function (r) { return r.json(); })
      .then(function (resp) {
        if (resp.ok) {
          showMsg("dl-msg",
            "<div class='alert alert-success'>✓ " + esc(t("settingsPages.dlCreatedAndSwitched", { file: resp.file || "" })) + "</div>", true);
          dlInit();
        } else {
          showMsg("dl-msg",
            "<div class='alert alert-error'>✗ " + esc(resp.error || t("settingsPages.dlCreateFailed")) + "</div>", true);
        }
      })
      .catch(function () {
        showMsg("dl-msg", "<div class='alert alert-error'>✗ " + esc(t("settingsPages.networkError")) + "</div>", true);
      });
  });
}

function dlToggleMaxSize() {
  var mg = document.getElementById("maxSizeGroup"),
    rot = document.getElementById("dl-rotation");
  if (mg && rot) mg.style.display = rot.value === "4" ? "block" : "none";
}
function dlTogglePcFields() {
  var f = document.getElementById("pcFields"),
    cb = document.getElementById("dl-pcEnabled");
  if (f && cb) f.style.display = cb.checked ? "block" : "none";
}
function closePopup() {
  var p = document.getElementById("popup");
  if (p) p.style.display = "none";
}

// ============================================================================
// Pass 5 phase 4 — schema-driven module manager via /api/modules
// ----------------------------------------------------------------------------
// Module-manager UI: a list of installed modules (name + live status chip +
// enable/disable toggle) on the left, and the selected module's schema-driven
// config form on the right.
//   GET  /api/modules            → [{id,name,enabled,hasUI}, ...]
//   GET  /api/modules/:id        → {id,name,enabled,hasUI,config}
//   GET  /api/modules/:id/schema → {fields:[…]}  (hasUI only; served gzipped.
//                                   Older firmware put it in the detail as a
//                                   JSON string instead — both are read.)
//   POST /api/modules/:id?csrf=  → {enabled, config}      (save; CSRF in query)
//   POST /api/modules/:id/enable?on=1                     (fast toggle)
// Schema field types: string | password | int | float | ipv4 | bool | color |
//   enum.  Optional keys: min, max, step, label, help, unit, group, options
//   (enum), showIf (string | {field:value}), pattern, required, default.
// Per-module status is derived best-effort from /api/status + the NTP sync
// status; modules without a live signal fall back to enabled/disabled.
// ============================================================================
var Modules = (function () {
  var current = null;               // selected module id
  var _ctx    = { st: {}, time: {} }; // cached status context
  var _list   = [];                 // cached module index
  var _detail = null;               // cached detail of current module
  var _dirty  = false;              // unsaved changes in the detail form
  // Bound once here (not per-function, unlike elsewhere in this file) since
  // every function below is a closure over this IIFE and I18n already
  // exists by the time settings.js runs (i18n.js loads first) — only the
  // *dictionaries* may still be registering, and t() re-resolves at call time.
  var t = window.I18n ? I18n.t : function (k) { return k; };

  function escAttr(v) { return esc(String(v == null ? "" : v)); }
  function _el(id) { return document.getElementById(id); }
  function _icons(el) { if (window.Icons && Icons.swap && el) Icons.swap(el); }
  function setMsg(html) { var el = _el("mod-msg"); if (el) el.innerHTML = html || ""; }
  function _find(id) { for (var i = 0; i < _list.length; i++) if (_list[i].id === id) return _list[i]; return null; }
  function _name(id) { var m = _find(id); return m ? m.name : id; }

  // ── status context (best-effort, from existing endpoints) ──────────────────
  function _fetchCtx() {
    function get(u) {
      return fetchWithTimeout(u, {}, 15000)
        .then(function (r) { return r.ok ? r.json() : {}; })
        .catch(function () { return {}; });
    }
    return Promise.all([get("/api/status"), get("/api/time_sync_status")])
      .then(function (a) { return { st: a[0] || {}, time: a[1] || {} }; });
  }

  // Short status chip for a module. Prefers the firmware-provided live status
  // (/api/modules → m.status = {text,tone}); falls back to the best-effort
  // client heuristic, then to enabled/disabled.
  function _status(m) {
    if (m && m.status && m.status.text) {
      var tone = m.status.tone;
      if (tone !== "ok" && tone !== "warn" && tone !== "err" && tone !== "dim") {
        tone = m.enabled ? "ok" : "dim";
      }
      return { text: m.status.text, tone: tone };
    }
    var st = _ctx.st || {}, tm = _ctx.time || {};
    if (m.id === "wifi") {
      if (st.ip && st.ip !== "0.0.0.0") {
        var bits = [];
        if (st.ssid) bits.push(st.ssid);
        bits.push(st.ip);
        if (st.rssi != null && st.rssi !== 0) bits.push(st.rssi + " dBm");
        return { text: bits.join(" · "), tone: "ok" };
      }
      return { text: t("settingsPages.modNotConnected"), tone: m.enabled ? "warn" : "dim" };
    }
    if (m.id === "time") {
      if (tm.result === 1)  return { text: t("settingsPages.modSynced"),     tone: "ok" };
      if (tm.result === -1) return { text: t("settingsPages.modSyncFailed"), tone: "warn" };
      return { text: m.enabled ? t("settingsPages.modNotSyncedYet") : t("settingsPages.modOff"), tone: "dim" };
    }
    return m.enabled ? { text: t("settingsPages.modEnabled"), tone: "ok" } : { text: t("settingsPages.modDisabled"), tone: "dim" };
  }

  function _chip(s) { return '<span class="mod-chip ' + s.tone + '">' + escAttr(s.text) + '</span>'; }

  // ── module list ────────────────────────────────────────────────────────────
  function renderList() {
    var host = _el("mod-list");
    if (!host) return;
    if (!_list.length) { host.innerHTML = '<div class="mod-empty">' + esc(t("settingsPages.modNoneRegistered")) + '</div>'; return; }
    host.innerHTML = "";
    _list.forEach(function (m) {
      if (!m || !m.id) return;
      var row = document.createElement("div");
      row.className = "mod-row" + (m.id === current ? " active" : "");
      row.setAttribute("data-mod", m.id);
      var s = _status(m);
      row.innerHTML =
        '<div class="mod-row-main">' +
          '<div class="mod-row-name">' + escAttr(m.name) +
            (m.hasUI ? "" : ' <span class="badge dim" style="font-size:9px">' + esc(t("settingsPages.modStatusOnlyBadge")) + '</span>') +
          '</div>' +
          (m.description ? '<div class="mod-row-desc">' + escAttr(m.description) + '</div>' : '') +
          '<div class="mod-row-status">' + _chip(s) + '</div>' +
        '</div>' +
        '<label class="switch mod-row-switch" title="' + escAttr(t("settingsPages.modEnableDisable")) + '">' +
          '<input type="checkbox"' + (m.enabled ? " checked" : "") + '><span></span>' +
        '</label>';
      row.addEventListener("click", function (ev) {
        if (ev.target.closest(".mod-row-switch")) return;   // toggle handled separately
        select(m.id);
      });
      var chk = row.querySelector(".mod-row-switch input");
      if (chk) chk.addEventListener("change", function () { toggle(m.id, this.checked); });
      host.appendChild(row);
    });
  }

  // ── enable / disable (no CSRF; rate-limited endpoint) ──────────────────────
  function toggle(id, on) {
    setMsg("");
    var m = _find(id);
    postWithCsrf("/api/modules/" + encodeURIComponent(id) + "/enable?on=" + (on ? "1" : "0"),
                     { method: "POST" }, 15000)
      .then(function (r) { return r.ok ? r.json() : null; })
      .then(function (res) {
        if (!res || !res.ok) {
          if (m) m.enabled = !on;       // revert
          renderList();
          setMsg('<div class="alert alert-error">' + esc(t(on ? "settingsPages.modCouldNotEnable" : "settingsPages.modCouldNotDisable", { name: _name(id) })) + '</div>');
          return;
        }
        if (m) m.enabled = on;
        if (current === id && _detail) { _detail.enabled = on; var en = _el("mod-enabled"); if (en) en.checked = on; }
        // refresh status chips after a toggle (may change wifi/time state)
        _fetchCtx().then(function (c) { _ctx = c; renderList(); });
        if (res.restartRequired) {
          setMsg('<div class="alert alert-info">' + esc(t(on ? "settingsPages.modEnabledRestartNeeded" : "settingsPages.modDisabledRestartNeeded", { name: _name(id) })) + '</div>');
        }
      })
      .catch(function () {
        if (m) m.enabled = !on;
        renderList();
        setMsg('<div class="alert alert-error">' + esc(t("settingsPages.modNetworkErrorToggling", { name: _name(id) })) + '</div>');
      });
  }

  // ── field rendering (richer) ────────────────────────────────────────────────
  function renderField(f, data) {
    var id = f.id;
    var val = (data && id in data) ? data[id] : (f.default != null ? f.default : "");
    var name = escAttr(id);
    var input;

    if (f.type === "bool") {
      // Rendered as a switch + label in the wrapper tail below.
      input = '<label class="switch"><input type="checkbox" name="' + name + '"' + (val ? " checked" : "") + '><span></span></label>';
    } else if (f.type === "enum") {
      input = '<select class="input" name="' + name + '">' + (f.options || []).map(function (o) {
        return '<option value="' + escAttr(o.v) + '"' + (String(val) === String(o.v) ? " selected" : "") + '>' + escAttr(o.l) + '</option>';
      }).join("") + '</select>';
    } else if (f.type === "color") {
      input = '<input type="color" class="input" name="' + name + '" value="' + escAttr(val) + '">';
    } else if (f.type === "password") {
      input = '<input type="password" class="input" name="' + name + '" value="' + escAttr(val) + '"' +
              (f.max ? ' maxlength="' + Number(f.max) + '"' : '') + (f.required ? " required" : "") + '>';
    } else if (f.type === "int" || f.type === "float") {
      var step = f.type === "float" ? (f.step != null ? Number(f.step) : "any") : (f.step != null ? Number(f.step) : 1);
      input = '<input type="number" class="input" name="' + name + '" value="' + escAttr(val) + '" step="' + step + '"' +
              (f.min != null ? ' min="' + Number(f.min) + '"' : '') +
              (f.max != null ? ' max="' + Number(f.max) + '"' : '') + (f.required ? " required" : "") + '>';
    } else {
      var pattern = f.type === "ipv4"
        ? ' pattern="^(?:(?:25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)\\.){3}(?:25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)$" title="' + escAttr(t("settingsPages.modIpv4Title")) + '"'
        : (f.pattern ? ' pattern="' + escAttr(f.pattern) + '"' : "");
      input = '<input type="text" class="input" name="' + name + '" value="' + escAttr(val) + '"' +
              (f.max ? ' maxlength="' + Number(f.max) + '"' : '') + (f.required ? " required" : "") + pattern + '>';
    }

    if (f.unit && f.type !== "bool") {
      input = '<div class="mod-field-unit">' + input + '<span class="mod-unit">' + escAttr(f.unit) + '</span></div>';
    }
    var showIf = f.showIf ? ' data-showif="' + esc(JSON.stringify(f.showIf)) + '"' : "";
    var help = f.help ? '<p class="mod-help">' + escAttr(f.help) + '</p>' : "";

    if (f.type === "bool") {
      return '<div class="field mod-bool" data-field="' + name + '"' + showIf + '>' +
               input + '<span class="mod-bool-label">' + escAttr(f.label || id) + '</span>' + help + '</div>';
    }
    var labelHtml = f.label ? '<label class="field-label">' + escAttr(f.label) + '</label>' : "";
    return '<div class="field" data-field="' + name + '"' + showIf + '>' + labelHtml + input + help + '</div>';
  }

  // Evaluate showIf spec against current form values.
  function applyShowIf(form) {
    var groups = form.querySelectorAll("[data-showif]");
    if (!groups.length) return;
    function vOf(n) { var el = form.elements[n]; if (!el) return ""; return el.type === "checkbox" ? (el.checked ? "1" : "") : el.value; }
    function match(spec) {
      if (typeof spec === "string") return !!vOf(spec);
      for (var k in spec) {
        var el = form.elements[k];
        var want = spec[k];
        // Boolean spec against a checkbox: compare checked state directly. An
        // unchecked checkbox's vOf() is "" (not "false"), so a plain string
        // compare would never match {field:false}.
        if (el && el.type === "checkbox" && typeof want === "boolean") {
          if (el.checked !== want) return false;
        } else if (String(vOf(k)) !== String(want)) {
          return false;
        }
      }
      return true;
    }
    function refresh() {
      groups.forEach(function (g) {
        var spec; try { spec = JSON.parse(g.getAttribute("data-showif")); } catch (e) { return; }
        g.style.display = match(spec) ? "" : "none";
      });
    }
    form.addEventListener("change", refresh);
    refresh();
  }

  // A <select> only ever yields a string, but most module enums are numbers
  // in the firmware (`cfg["rotation"] | (int)d.rotation`), and ArduinoJson's
  // `|` falls back to the default for "2" — the change was silently dropped
  // while the save answered ok. Send the option's own value, with its type.
  function _enumValue(f, v) {
    var opts = f.options || [];
    for (var i = 0; i < opts.length; i++) if (String(opts[i].v) === v) return opts[i].v;
    return v;
  }

  function collect(form, schema) {
    var out = {};
    (schema.fields || []).forEach(function (f) {
      if (!f || !f.id) return;
      var el = form.elements[f.id];
      if (!el) return;
      // A cleared number field is left out, so the firmware keeps what it
      // has (`cfg["pin"] | _pin`). Sending 0 put the heater on GPIO 0 when
      // its pin was cleared, where -1 means "none".
      if ((f.type === "int" || f.type === "float") && el.value === "") return;
      if (f.type === "bool")        out[f.id] = el.checked;
      else if (f.type === "int")    out[f.id] = parseInt(el.value, 10);
      else if (f.type === "float")  out[f.id] = parseFloat(el.value);
      else if (f.type === "enum")   out[f.id] = _enumValue(f, el.value);
      else                          out[f.id] = el.value;
    });
    return out;
  }

  function renderDetail(detail) {
    _detail = detail; _dirty = false;
    var title = _el("mod-detail-title");
    if (title) { title.innerHTML = '<span data-icon="sliders"></span> ' + escAttr(detail.name); _icons(title); }
    var host = _el("mod-host");
    if (!host) return;

    var descHtml = detail.description
      ? '<p class="mod-detail-desc">' + escAttr(detail.description) + '</p>' : "";

    if (!detail.hasUI || !detail.schema) {
      host.innerHTML = descHtml +
        '<p class="hint">' + esc(t("settingsPages.modNoConfigurableForm")) + '</p>' +
        (detail.config ? '<pre class="mod-config">' + esc(JSON.stringify(detail.config, null, 2)) + '</pre>' : "");
      return;
    }
    var schema;
    try { schema = typeof detail.schema === "string" ? JSON.parse(detail.schema) : detail.schema; }
    catch (e) { host.innerHTML = '<p class="hint">' + esc(t("settingsPages.modBadSchemaJson")) + '</p>'; return; }

    var fieldsHtml = "", lastGroup = null;
    (schema.fields || []).forEach(function (f) {
      if (!f || !f.id) return;
      var g = f.group || "";
      if (g !== lastGroup) { if (g) fieldsHtml += '<div class="mod-group-head">' + escAttr(g) + '</div>'; lastGroup = g; }
      fieldsHtml += renderField(f, detail.config || {});
    });

    host.innerHTML = descHtml +
      '<form id="mod-form" novalidate>' +
        '<div class="field mod-bool">' +
          '<label class="switch"><input type="checkbox" id="mod-enabled" name="__enabled"' + (detail.enabled ? " checked" : "") + '><span></span></label>' +
          '<span class="mod-bool-label">' + esc(t("settingsPages.modModuleEnabled")) + '</span>' +
        '</div>' +
        fieldsHtml +
        '<div class="mod-actions">' +
          '<button type="submit" class="btn primary" id="mod-save" disabled><span data-icon="save"></span> ' + esc(t("common.save")) + '</button>' +
          '<button type="button" class="btn" id="mod-reset">' + esc(t("settingsPages.modReset")) + '</button>' +
          '<span class="mod-dirty" id="mod-dirty" style="display:none">' + esc(t("settingsPages.modUnsavedChanges")) + '</span>' +
        '</div>' +
      '</form>';
    _icons(host);

    var form = _el("mod-form");
    if (!form) return;
    applyShowIf(form);
    var saveBtn = _el("mod-save"), dirtyEl = _el("mod-dirty");
    function markDirty() { if (!_dirty) { _dirty = true; if (saveBtn) saveBtn.disabled = false; if (dirtyEl) dirtyEl.style.display = ""; } }
    form.addEventListener("input", markDirty);
    form.addEventListener("change", markDirty);
    var resetBtn = _el("mod-reset");
    if (resetBtn) resetBtn.addEventListener("click", function () { _dirty = false; select(detail.id, true); });

    form.addEventListener("submit", function (ev) {
      ev.preventDefault();
      if (!form.checkValidity()) { form.reportValidity(); return; }
      if (saveBtn) { saveBtn.disabled = true; saveBtn.textContent = t("settingsPages.saving"); }
      var body = { enabled: form.elements["__enabled"].checked, config: collect(form, schema) };
      save(detail.id, body).then(function (res) {
        if (res && res.ok) {
          _dirty = false; if (dirtyEl) dirtyEl.style.display = "none";
          if (saveBtn) { saveBtn.innerHTML = '<span data-icon="save"></span> ' + esc(t("common.save")); _icons(saveBtn); }
          setMsg('<div class="alert alert-success">' + esc(t("settingsPages.modSaved", { name: detail.name })) + '</div>');
          var m = _find(detail.id); if (m) m.enabled = body.enabled;
          _fetchCtx().then(function (c) { _ctx = c; renderList(); });
        } else {
          if (saveBtn) { saveBtn.disabled = false; saveBtn.innerHTML = '<span data-icon="save"></span> ' + esc(t("common.save")); _icons(saveBtn); }
          setMsg('<div class="alert alert-error">' + esc(res && res.error ? res.error + "." : t("settingsPages.saveFailed")) + '</div>');
        }
      }).catch(function () {
        if (saveBtn) { saveBtn.disabled = false; saveBtn.innerHTML = '<span data-icon="save"></span> ' + esc(t("common.save")); _icons(saveBtn); }
        setMsg('<div class="alert alert-error">' + esc(t("settingsPages.modNetworkErrorSaving")) + '</div>');
      });
    });

    // OTA gets a read-only status + actions panel below its settings form.
    if (detail.id === "ota") _renderOtaActions(host, detail.config || {});
    if (detail.id === "forecast") _renderForecastActions(host, detail.status || {});
  }

  // ── Forecast-only status + "refresh now" ───────────────────────────────────
  // The button only asks: the device fetches on its export task a moment
  // later, so the panel polls the module's status until fetchedAt moves.
  // st.refresh is present only on builds that serve /kindle/forecast.
  function _renderForecastActions(host, st) {
    function age(ts) {
      if (!ts) return t("settingsPages.modFcNever");
      var m = Math.max(0, Math.floor((Date.now() / 1000 - ts) / 60));
      return m < 60 ? t("settingsPages.modFcAgeMin", { n: m })
                    : t("settingsPages.modFcAgeH", { n: Math.floor(m / 60) });
    }
    function rows(s) {
      function row(k, v) {
        return '<div class="mod-ota-row"><span>' + escAttr(k) + '</span><b>' + escAttr(v) + '</b></div>';
      }
      return row(t("settingsPages.modFcProvider"), s.provider === "owm" ? "OpenWeatherMap" : "Open-Meteo") +
             row(t("settingsPages.modFcLast"), age(s.fetchedAt)) +
             row(t("settingsPages.modFcFailures"), String(s.failures || 0));
    }
    var panel = document.createElement("div");
    panel.className = "mod-ota-panel";
    panel.innerHTML =
      '<div class="mod-group-head">' + esc(t("settingsPages.modFcHead")) + '</div>' +
      '<div id="fc-rows">' + rows(st) + '</div>' +
      (st.refresh ? '<div class="mod-actions"><button type="button" class="btn" id="fc-refresh">' +
                    esc(t("settingsPages.modFcRefresh")) + '</button></div>' : '');
    host.appendChild(panel);

    var btn = _el("fc-refresh");
    if (!btn) return;
    btn.addEventListener("click", function () {
      btn.disabled = true;
      // Polled for as long as the collector says the fetch is queued or
      // running ("pending") — OWM is two HTTPS requests at up to six seconds
      // each, so any fixed wait is either too short or too long — with a cap
      // so a collector that never clears it cannot keep the button disabled.
      var before = st.fetchedAt || 0, until = Date.now() + 45000;
      function done(html) { btn.disabled = false; if (html) setMsg(html); }
      function poll() {
        fetchWithTimeout("/api/modules/forecast", {}, 10000)
          .then(function (r) { return r.json(); })
          .then(function (d) {
            var s = (d && d.status) || {};
            var box = _el("fc-rows");
            if (box) box.innerHTML = rows(s);
            if (s.pending && Date.now() < until) {
              setTimeout(poll, 2000);
            } else if ((s.fetchedAt || 0) !== before) {
              done('<div class="alert alert-success">' + esc(t("settingsPages.modFcUpdated")) + '</div>');
            } else {
              done('<div class="alert alert-error">' + esc(t("settingsPages.modFcNoAnswer")) + '</div>');
            }
          })
          .catch(function () { done('<div class="alert alert-error">' + esc(t("settingsPages.modFcNoAnswer")) + '</div>'); });
      }
      fetchWithTimeout(st.refresh + "?t=1", {}, 10000)
        .then(function (r) { return r.text(); })
        .then(function (txt) {
          txt = (txt || "").trim();
          if (txt === "ok") {
            setMsg('<div class="alert alert-info">' + esc(t("settingsPages.modFcFetching")) + '</div>');
            setTimeout(poll, 2000);
          } else if (txt.indexOf("wait ") === 0) {
            done('<div class="alert alert-warning">' + esc(t("settingsPages.modFcWait", { sec: txt.slice(5) })) + '</div>');
          } else if (txt === "offline") {
            done('<div class="alert alert-warning">' + esc(t("settingsPages.modFcOffline")) + '</div>');
          } else {
            done('<div class="alert alert-warning">' + esc(t("settingsPages.modFcOff")) + '</div>');
          }
        })
        .catch(function () { done('<div class="alert alert-error">' + esc(t("settingsPages.modFcNoAnswer")) + '</div>'); });
    });
  }

  // ── OTA-only status & actions panel (partition info + confirm/rollback) ─────
  function _renderOtaActions(host, cfg) {
    function row(k, v) {
      return '<div class="mod-ota-row"><span>' + escAttr(k) + '</span><b>' + escAttr(v) + '</b></div>';
    }
    var pending = !!cfg.pendingVerify;
    var cdSec   = (typeof cfg.confirmInMs === "number" && cfg.confirmInMs > 0)
                    ? Math.ceil(cfg.confirmInMs / 1000) : 0;
    var panel = document.createElement("div");
    panel.className = "mod-ota-panel";
    panel.innerHTML =
      '<div class="mod-group-head">' + esc(t("settingsPages.modOtaPartitionRollback")) + '</div>' +
      row(t("settingsPages.modOtaRunning"), cfg.running || "?") +
      row(t("settingsPages.modOtaPrevious"), cfg.previous || "—") +
      row(t("settingsPages.modOtaRollbackOnCrash"), cfg.rollbackCapable ? t("settingsPages.modOtaSupported") : t("settingsPages.modOtaManualOnly")) +
      (pending
        ? '<div class="alert alert-warning">' + esc(t("settingsPages.modOtaPendingVerification")) +
            (cdSec > 0 ? esc(t("settingsPages.modOtaAutoConfirmsIn", { sec: cdSec }))
                       : esc(t("settingsPages.modOtaManualConfirmRequired"))) + '</div>'
        : '<div class="alert alert-success">' + esc(t("settingsPages.modOtaFirmwareConfirmed")) + '</div>') +
      '<div class="mod-actions">' +
        (pending ? '<button type="button" class="btn primary" id="ota-confirm">' + esc(t("settingsPages.modOtaConfirmNow")) + '</button>' : '') +
        ((cfg.rollbackCapable || (cfg.previous && cfg.previous !== "—"))
            ? '<button type="button" class="btn" id="ota-rollback">' + esc(t("settingsPages.modOtaRollBack")) + '</button>' : '') +
      '</div>';
    host.appendChild(panel);

    var cBtn = _el("ota-confirm");
    if (cBtn) cBtn.addEventListener("click", function () {
      cBtn.disabled = true;
      // /api/ota/confirm is not CSRF-gated; postWithCsrf's ?csrf= is harmless.
      postWithCsrf("/api/ota/confirm", { method: "POST" }, 15000)
        .then(function (r) {
          if (!r.ok) throw new Error("HTTP " + r.status);
          return r.json().catch(function () { return {}; });
        })
        .then(function (d) {
          if (d && d.ok === false) throw new Error(d.error || t("settingsPages.modOtaConfirmFailed"));
          setMsg('<div class="alert alert-success">' + esc(t("settingsPages.modOtaFirmwareConfirmedDot")) + '</div>');
          select("ota", true);
        })
        .catch(function (err) {
          cBtn.disabled = false;
          setMsg('<div class="alert alert-error">' + esc(t("settingsPages.modOtaConfirmFailedWith", {
            msg: err && err.message ? err.message : String(err),
          })) + '</div>');
        });
    });

    var rBtn = _el("ota-rollback");
    if (rBtn) rBtn.addEventListener("click", function () {
      if (!confirm(t("settingsPages.confirmRollback"))) return;
      rBtn.disabled = true;
      postWithCsrf("/api/ota/rollback", { method: "POST" }, 15000)
        .then(function (r) {
          if (!r.ok) throw new Error("HTTP " + r.status);
          return r.json().catch(function () { return {}; });
        })
        .then(function (d) {
          if (d && d.ok === false) throw new Error(d.error || t("settingsPages.modOtaRollbackFailed"));
          setMsg('<div class="alert alert-info">' + esc(t("settingsPages.modOtaRollingBack")) + '</div>');
        })
        .catch(function (err) {
          // A successful rollback restarts the device and aborts this request,
          // so a network error here is expected. Only an explicit HTTP status
          // means the request was actually rejected.
          if (err && err.message && err.message.indexOf("HTTP") === 0) {
            rBtn.disabled = false;
            setMsg('<div class="alert alert-error">' + esc(t("settingsPages.modOtaRollbackFailedWith", { msg: err.message })) + '</div>');
          } else {
            setMsg('<div class="alert alert-info">' + esc(t("settingsPages.modOtaRollbackRequested")) + '</div>');
          }
        });
    });
  }

  // Every way of failing used to arrive here as the same "Could not reach
  // /api/modules", with nothing on the console — so a device that answered
  // the URL perfectly well in a browser tab but shipped a body the SPA could
  // not parse looked identical to one that was off the network. Name which
  // one happened, and do not claim more than fetch() can actually tell us.
  //
  // In particular a reply cut short mid-stream — an ESPAsyncWebServer that
  // runs out of heap, a device that reboots mid-response — does NOT surface
  // as a JSON error. The promise rejects with a bare "TypeError: Failed to
  // fetch", the same rejection an unplugged device gives: once the body
  // breaks, Chrome reports the transfer as failed and there is nothing left
  // to parse. So TypeError has to name both possibilities rather than assert
  // the device was never reached, which is the reading that would send
  // someone off checking their wiring while the firmware is the problem.
  // SyntaxError is the narrower case: a COMPLETE body that is not JSON
  // (a stray control byte, an HTML error page), which does parse-and-fail.
  function _reason(e) {
    if (!e) return t("settingsPages.modErrUnknown");
    if (e.name === "AbortError")  return t("settingsPages.modErrTimeout");
    if (e.name === "SyntaxError") return t("settingsPages.modErrBadJson");
    if (e.message && e.message.indexOf("HTTP ") === 0) {
      return t("settingsPages.modErrHttp", { status: e.message.slice(5) });
    }
    if (e.name === "TypeError") return t("settingsPages.modErrTransport");
    return t("settingsPages.modErrNetwork");
  }

  // Shared by both loaders.
  //
  // The timeout is ours rather than fetchWithTimeout's. That helper clears
  // its abort timer in a .finally() on the fetch promise (core.js), and that
  // promise settles when the response HEADERS arrive — so the body read runs
  // with no deadline at all. A device that answers and then stalls mid-body
  // leaves this page on "Loading…" forever: no reason, no retry, which is
  // the reported symptom with the diagnosis stripped out of it. Race the
  // whole read, headers and body, against one deadline.
  //
  // r.json()'s SyntaxError names neither the url nor the request, so log it.
  function _getJson(url, ms) {
    ms = ms || 15000;
    var ctrl = new AbortController();
    var timer = null;
    var read = fetch(url, { signal: ctrl.signal }).then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json().catch(function (e) {
        console.error("Modules: " + url + " did not return usable JSON:", e);
        throw e;
      });
    });
    var deadline = new Promise(function (_, reject) {
      timer = setTimeout(function () {
        ctrl.abort();
        // Match what an aborted fetch rejects with, so _reason() reads one
        // shape whichever of the two fires first.
        var e = new Error("timed out"); e.name = "AbortError"; reject(e);
      }, ms);
    });
    return Promise.race([read, deadline]).finally(function () {
      clearTimeout(timer);
    });
  }

  function loadList()     { return _getJson("/api/modules"); }
  // The schema only changes with the firmware, so it is fetched once per
  // module per page load and the detail (config, status) every time.
  // When the index already says the module has a form, both requests go out
  // together rather than one after the other. A schema that fails to load
  // fails the whole detail (and is asked for again next time), so a module
  // with a form is never drawn as one without.
  var _schemas = {};
  function loadDetail(id) {
    var url = "/api/modules/" + encodeURIComponent(id);
    function schemaFor() {
      var s = _schemas[id];
      if (!s) {
        s = _schemas[id] = _getJson(url + "/schema");
        s.catch(function () { if (_schemas[id] === s) delete _schemas[id]; });
      }
      return s;
    }
    var entry = _list.filter(function (m) { return m.id === id; })[0];
    var early = entry && entry.hasUI ? schemaFor() : null;
    if (early) early.catch(function () {});   // reported through the detail below
    return _getJson(url).then(function (d) {
      if (!d || !d.hasUI || d.schema) return d;   // no form, or an older firmware's inline one
      return (early || schemaFor()).then(function (sc) { d.schema = sc; return d; });
    });
  }
  function save(id, body) {
    // POST /api/modules/:id is CSRF-gated and reads the token from the query
    // string only — postWithCsrf appends ?csrf=<token> and retries once on 403.
    return postWithCsrf("/api/modules/" + encodeURIComponent(id),
      { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) }, 30000)
      .then(function (r) { return r.json(); });
  }

  function select(id, force) {
    if (!force && _dirty && id !== current && !confirm(t("settingsPages.confirmDiscardChanges"))) { renderList(); return; }
    current = id; _dirty = false;
    setMsg("");
    renderList();
    var host = _el("mod-host"); if (host) host.innerHTML = '<p class="hint">' + esc(t("common.loading")) + '</p>';
    loadDetail(id).then(function (d) {
      if (!d) { if (host) host.innerHTML = '<p class="hint">' + esc(t("settingsPages.modCouldNotLoad")) + '</p>'; return; }
      renderDetail(d);
    }).catch(function (e) {
      var h = _el("mod-host");
      if (h) {
        h.innerHTML = '<p class="hint">' + esc(t("settingsPages.modCouldNotLoad")) +
                      ' <span class="mono">' + esc(_reason(e)) + '</span></p>';
      }
    });
  }

  function init() {
    current = null; _dirty = false; _detail = null;
    var list = _el("mod-list");
    if (list) list.innerHTML = '<div class="mod-empty">' + esc(t("common.loading")) + '</div>';
    setMsg("");
    Promise.all([loadList(), _fetchCtx()]).then(function (a) {
      var l = a[0];
      _ctx = a[1] || { st: {}, time: {} };
      if (!l || !l.length) {
        _list = [];
        if (list) list.innerHTML = '<div class="mod-empty">' + esc(t("settingsPages.modNoneRegistered")) + '</div>';
        var host = _el("mod-host"); if (host) host.innerHTML = '<p class="hint">' + esc(t("settingsPages.modNoneToConfigure")) + '</p>';
        return;
      }
      _list = l;
      // Rendering is not loading. A throw in here — a malformed entry that
      // renderList() guards against but select() does not, say — would
      // otherwise land in the catch below and be reported, confidently and
      // wrongly, as the device failing to answer.
      try {
        renderList();
        select(l[0].id);
      } catch (err) {
        console.error("Modules: the list loaded but could not be rendered:", err);
        if (list) {
          list.innerHTML = '<div class="mod-empty">' +
            esc(t("settingsPages.modCouldNotRender")) + '</div>';
        }
      }
    }).catch(function (e) {
      console.error("Modules: could not load /api/modules:", e);
      if (list) {
        list.innerHTML =
          '<div class="mod-empty">' + esc(t("settingsPages.modCouldNotReach")) +
            '<div class="mod-err-why">' + esc(_reason(e)) + '</div>' +
            '<button type="button" class="btn" id="mod-retry">' + esc(t("common.retry")) + '</button>' +
          '</div>';
        var rb = _el("mod-retry");
        if (rb) rb.addEventListener("click", function () { init(); });
      }
    });
  }

  return { init: init, select: select, toggle: toggle };
})();

// Event-dispatcher entry points (modulesInit is called by pageInit)
function modulesInit() { Modules.init(); }
function modulesSelect(id) { Modules.select(id); }

// Enrol markup-reachable handlers.  See core.js::Handlers for the whitelist
// rationale.  modulesInit is called internally by pageInit, not via markup,
// so it is left out here.
// Settings-hub filter — #settings-search shipped with no handler, so typing
// in it did nothing. Matches row title/sub text; hides sections whose rows
// all miss and shows the #settings-no-match empty state.
// Redesign 2a swapped .set-card grid cells for .hub-row status rows — the
// selector below follows that, keeping the same filter behaviour.
function settingsHubFilter() {
  var q = (this.value || "").trim().toLowerCase();
  var any = false;
  document.querySelectorAll("#settings-grid .hub-row").forEach(function (c) {
    var hit = !q || c.textContent.toLowerCase().indexOf(q) !== -1;
    c.classList.toggle("search-hide", !!q && !hit);
    c.classList.toggle("search-match", !!q && hit);
    if (hit) any = true;
  });
  document.querySelectorAll("#settings-grid .settings-section").forEach(function (sec) {
    var visible = sec.querySelector(".hub-row:not(.search-hide)");
    sec.style.display = visible ? "" : "none";
  });
  var nomatch = document.getElementById("settings-no-match");
  if (nomatch) nomatch.style.display = any ? "none" : "";
}

// ============================================================================
// SETTINGS HUB — status rows (redesign 2a)
// ----------------------------------------------------------------------------
// Paints what's cheap immediately from the already-cached ST/CFG (populated
// by core.js before first navigation), then lazy-fills the rows that need an
// extra round trip: Platform's sensor count and Export's channel count both
// live in platform_config.json (one shared fetch), Nodes needs the ESP-NOW
// and Remote status endpoints, and the E-ink row needs the Kindle config +
// slots endpoints. Every one of those four endpoints only exists when its
// firmware feature was compiled in (#ifdef FEATURE_..., src/web/ApiHandlers.cpp)
// — a 404 from any of them is read as "not in this build", never guessed.
// ============================================================================
var HUB_ROTATION_KEYS = ["rotationNone", "rotationDaily", "rotationWeekly", "rotationMonthly", "rotationSize"];
var HUB_MODE_KEYS = ["modeLegacy", "modeContinuous", "modeHybrid"];

function _hubBadge(cls, text) {
  return '<span class="badge ' + cls + ' mono">' + esc(text) + '</span>';
}

function hubStatusInit() {
  var t = window.I18n ? I18n.t : function (k) { return k; };
  var notInBuild = [];

  // ── Device (ST, no fetch) ────────────────────────────────────────────────
  // esc(): both halves are device-supplied (the name is free text the reader
  // typed on the Device page) and this row writes innerHTML, unlike every
  // other one here, which goes through _hubBadge's escaping.
  setEl2("hub-st-device", esc((ST.device || ST.deviceName || "—") +
    (ST.deviceId ? " · " + String(ST.deviceId).toLowerCase() : "")));

  // ── Platform mode (ST.caps.platformMode, no fetch) ──────────────────────
  var modeIdx = ST.caps && typeof ST.caps.platformMode === "number" ? ST.caps.platformMode : null;
  var modeHtml = modeIdx !== null && HUB_MODE_KEYS[modeIdx]
    ? _hubBadge("acc", t("settingsHub." + HUB_MODE_KEYS[modeIdx]))
    : _hubBadge("dim", t("settingsHub.notAvailable"));
  setEl2("hub-st-platform", modeHtml + '<span id="hub-st-platform-sensors"></span>');

  // ── Network & time (ST, no fetch) ────────────────────────────────────────
  var netHtml = ST.wifi === "client"
    ? _hubBadge("ok", t("settingsHub.wifiClient"))
    : _hubBadge("dim", t("settingsHub.apMode"));
  var timeKey = ST.timeSource === "ntp" ? "timeNtp"
    : ST.timeSource === "rtc" ? "timeRtc"
    : ST.timeSource === "busy" ? "timeBusy"
    : "timeUnknown";
  var timeCls = ST.timeSource === "ntp" || ST.timeSource === "rtc" ? "ok" : "warn";
  setEl2("hub-st-netime", netHtml + _hubBadge(timeCls, t("settingsHub." + timeKey)));

  // ── Data log (CFG.datalog, no fetch) ─────────────────────────────────────
  var dl = (CFG && CFG.datalog) || null;
  if (dl) {
    var rotKey = HUB_ROTATION_KEYS[dl.rotation] || HUB_ROTATION_KEYS[0];
    setEl2("hub-st-datalog", esc((dl.prefix || "datalog")) + " · " + esc(t("settingsHub." + rotKey)));
  } else {
    setEl2("hub-st-datalog", t("settingsHub.notAvailable"));
  }

  // ── Files (ST.fsPct, no fetch — reflects the active storage at boot) ────
  if (typeof ST.fsPct === "number") {
    var pct = Math.round(ST.fsPct);
    var barCls = pct >= 90 ? "warn" : "";
    setEl2("hub-st-files",
      '<span class="storage-bar" style="width:60px"><span class="' + barCls + '" style="width:' + pct + '%"></span></span>' +
      '<span class="mono" style="font-size:12px">' + pct + '%</span>');
  } else {
    setEl2("hub-st-files", _hubBadge("dim", t("settingsHub.notAvailable")));
  }

  // ── Platform sensor count + Export channel count (one shared fetch) ─────
  fetchWithTimeout("/api/platform_config", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (pc) {
      var sensors = document.getElementById("hub-st-platform-sensors");
      if (sensors) sensors.innerHTML = " " + _hubBadge("dim", t("settingsHub.sensorsCount", { n: (pc.sensors || []).length }));

      var exp = pc.export || {};
      var caps = (ST && ST.caps && ST.caps.exporters) || ["mqtt", "http", "sensor_community", "opensensemap"];
      var enabled = caps.filter(function (k) {
        return exp[k] && exp[k].enabled;
      }).length;
      setEl2("hub-st-export", enabled
        ? _hubBadge("ok", t("settingsHub.exportChannels", { n: enabled }))
        : _hubBadge("dim", t("settingsHub.exportNone")));
    })
    .catch(function () {
      var sensors = document.getElementById("hub-st-platform-sensors");
      if (sensors) sensors.innerHTML = "";
      setEl2("hub-st-export", _hubBadge("dim", t("settingsHub.notAvailable")));
    });

  // ── Nodes: merge ESP-NOW + WiFi remote (two endpoints, either may 404 if
  //    its feature isn't compiled in — that's the build-absence signal). ──
  var espnowP = fetchWithTimeout("/api/espnow/status", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .catch(function (status) { return { __absent: status === 404 }; });
  var remoteP = fetchWithTimeout("/api/remote/status", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .catch(function (status) { return { __absent: status === 404 }; });
  Promise.all([espnowP, remoteP]).then(function (res) {
    var en = res[0], rn = res[1];
    if (en.__absent) notInBuild.push("FEATURE_ESPNOW");
    if (rn.__absent) notInBuild.push("FEATURE_REMOTE_NODES");
    var nodes = [].concat((en.nodes || [])).concat((rn.nodes || []));
    var row = document.getElementById("hub-row-nodes");
    if (!nodes.length) {
      setEl2("hub-st-nodes", en.__absent && rn.__absent
        ? _hubBadge("dim", t("settingsHub.notAvailable"))
        : _hubBadge("dim", t("settingsHub.nodesNone")));
    } else {
      var offline = nodes.filter(function (n) {
        return n.offline === true || n.online === false;
      }).length;
      if (offline > 0) {
        setEl2("hub-st-nodes", _hubBadge("warn", t("settingsHub.nodesOfflineOf", { off: offline, total: nodes.length })));
        if (row) row.classList.add("hub-row-attn");
      } else {
        setEl2("hub-st-nodes", _hubBadge("ok", t("settingsHub.nodesAllOnline", { total: nodes.length })));
      }
    }
    _hubMaybeShowNotInBuild(notInBuild, t);
  });

  // ── E-ink dashboard zones (two endpoints; 404 => not in this build) ─────
  var kdConfigP = fetchWithTimeout("/api/kindle/config", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .catch(function (status) { return { __absent: status === 404 }; });
  var kdSlotsP = fetchWithTimeout("/api/kindle/slots", {}, 15000)
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .catch(function (status) { return { __absent: status === 404 }; });
  Promise.all([kdConfigP, kdSlotsP]).then(function (res) {
    var kc = res[0], ks = res[1];
    if (kc.__absent || ks.__absent) {
      notInBuild.push("FEATURE_KINDLE_DASHBOARD");
      setEl2("hub-st-kindle", _hubBadge("dim", t("settingsHub.notAvailable")));
    } else {
      var zones = (ks.zones && typeof ks.zones === "object") ? ks.zones : {};
      var order = ks.order || Object.keys(zones);
      var total = order.length || 11;
      var filled = 0;
      order.forEach(function (o) {
        var key = o && o.key !== undefined ? o.key : o;
        var z = zones[key];
        if (z && z.sensor && z.metric) filled++;
      });
      var cadenceHtml = kc.refresh_sec
        ? " " + _hubBadge("dim", t("settingsHub.everyMin", { m: Math.round(kc.refresh_sec / 60) }))
        : "";
      setEl2("hub-st-kindle", _hubBadge("dim", t("settingsHub.zonesFilled", { filled: filled, total: total })) + cadenceHtml);
    }
    _hubMaybeShowNotInBuild(notInBuild, t);
  });
}

// Both async probes (nodes + kindle) call this after they land; only once
// both have reported in do we know the full not-in-build list, so each call
// just re-renders from the array accumulated so far — settling twice is
// harmless (innerHTML replace) and avoids a fragile "wait for both" join.
function _hubMaybeShowNotInBuild(list, t) {
  var card = document.getElementById("hub-not-in-build");
  var listEl = document.getElementById("hub-not-in-build-list");
  if (!card || !listEl) return;
  if (!list.length) { card.style.display = "none"; return; }
  listEl.innerHTML = list.map(function (f) { return _hubBadge("dim", f); }).join(" ");
  card.style.display = "";
  if (window.Icons && Icons.swap) Icons.swap(card);
}

// textContent is unsafe here — several callers build small badge HTML
// fragments (_hubBadge already escapes the interpolated text). Kept as a
// tiny helper instead of reaching for showMsg() (which auto-clears).
function setEl2(id, html) {
  var e = document.getElementById(id);
  if (e) e.innerHTML = html;
}

registerHandlers({
  settingsHubFilter: settingsHubFilter,
  regenDevId: regenDevId,
  toggleManualId: toggleManualId,
  changelogToggle: changelogToggle,
  changelogClose: changelogClose,
  themeSave: themeSave,
  themeToggleChartPath: themeToggleChartPath,
  themeRestoreDefault: themeRestoreDefault,
  accentSelect: accentSelect,
  densitySelect: densitySelect,
  netToggleMode: netToggleMode,
  netToggleStatic: netToggleStatic,
  netScanWifi: netScanWifi,
  netTestWifi: netTestWifi,
  netSaveForm: netSaveForm,
  timeSetManual: timeSetManual,
  timeSyncNTP: timeSyncNTP,
  timeRtcProtect: timeRtcProtect,
  timeFlushLogs: timeFlushLogs,
  timeBackupBoot: timeBackupBoot,
  timeRestoreBoot: timeRestoreBoot,
  dlDeleteFile: dlDeleteFile,
  dlSwitchFile: dlSwitchFile,
  dlCreateFile: dlCreateFile,
  dlColsReset: dlColsReset,
  dlUpdatePreview: dlUpdatePreview,
  dlColsChanged: dlColsChanged,
  dlToggleMaxSize: dlToggleMaxSize,
  timeDstPreview: timeDstPreview,
  dlTogglePcFields: dlTogglePcFields,
  settingsImport: settingsImport,
  otaFileSelected: otaFileSelected,
  otaUpload: otaUpload,
  closePopup: closePopup,
  modulesSelect: modulesSelect,
});

