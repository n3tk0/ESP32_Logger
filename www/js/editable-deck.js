/**
 * /www/js/editable-deck.js — editable card deck (vanilla, no React)
 *
 * Port of the design system's editable.jsx + MasonryDeck. Provides:
 *   • drag-reorder via Pointer Events (works on touch + mouse + pen)
 *   • per-card span chips (3 / 4 / 6 / 8 / 12 of 12)
 *   • per-card height chips (auto / S / M / L / XL)
 *   • hide-to-tray + restore + add-from-library
 *   • optional "group by" (opts.groupBy): a heading row over each group
 *   • live-mode masonry packing (no row-height gaps)
 *   • localStorage persistence per page
 *
 * Used by Overview, Sensors and Alerts pages. Each page calls
 *   EditableDeck.mount({ pageId, container, registry, defaults });
 * and supplies a `registry` mapping id → { title, icon, render(card) }.
 *
 * No external deps. CSS lives in style.css under "EDITABLE DECK".
 */

"use strict";

(function () {

  // Guarded i18n lookup — same idiom as nodes.js's ndT() / iot-extensions.js's ieT().
  function edT(key, vars) { return window.I18n ? I18n.t(key, vars) : key; }

  // A registry's `title` is a module-level literal that its own file evaluates
  // once at load, so it hands us an i18n key rather than text — resolving it
  // there would freeze every card name in the language that loaded first.
  // Resolve here, at render time. A registry may instead give a function
  // (title built from a sensor id + a translated label), called each render.  I18n.t() echoes a key it has no entry for,
  // so a registry that supplies plain text still comes back unchanged.
  function metaTitle(meta) {
    var s = (meta && meta.title) || "";
    if (typeof s === "function") return s();
    if (!window.I18n || !s) return s;
    var out = I18n.t(s);
    return out === s ? s : out;
  }

  var STORAGE_PREFIX = "esp32logger.layout.";
  var ALLOWED_SPANS  = [3, 4, 6, 8, 12];
  // Fixed card heights in px, keyed by the chip label. A card with no `h`
  // takes its natural height and stretches to the tallest card of its row;
  // a card with one keeps exactly that height and scrolls what does not fit.
  var HEIGHTS        = { S: 120, M: 200, L: 300, XL: 420 };
  var HEIGHT_KEYS    = ["", "S", "M", "L", "XL"];
  var COLUMNS        = 12;
  var GAP            = 14;
  var THUMB_HEIGHT   = 96;

  // ── Helpers ────────────────────────────────────────────────────────────────
  function reIcons(el) {
    if (window.Icons && Icons.swap) Icons.swap(el || document.body);
  }

  function loadCards(pageId, defaults, registry) {
    try {
      var raw = localStorage.getItem(STORAGE_PREFIX + pageId);
      if (raw) {
        var parsed = JSON.parse(raw);
        var known = {};
        defaults.forEach(function (d) { known[d.id] = true; });
        if (registry) Object.keys(registry).forEach(function (k) { known[k] = true; });
        var filtered = parsed.filter(function (c) { return known[c.id]; });
        var have = {};
        filtered.forEach(function (c) { have[c.id] = true; });
        var add = defaults.filter(function (d) { return !have[d.id]; });
        return filtered.concat(add.map(function (d) { return { id:d.id, span:d.span }; }));
      }
    } catch (e) {}
    return defaults.map(function (d) { return { id:d.id, span:d.span }; });
  }

  function loadFlag(pageId, name) {
    try { return localStorage.getItem(STORAGE_PREFIX + pageId + "." + name) === "1"; }
    catch (e) { return false; }
  }
  function saveFlag(pageId, name, on) {
    try { localStorage.setItem(STORAGE_PREFIX + pageId + "." + name, on ? "1" : "0"); }
    catch (e) {}
  }

  function saveCards(pageId, cards) {
    try { localStorage.setItem(STORAGE_PREFIX + pageId, JSON.stringify(cards)); }
    catch (e) {}
  }

  // ── Masonry packer ─────────────────────────────────────────────────────────
  // Places each card at the leftmost columns whose top cursors share the
  // lowest position. The columns it spans then advance to that card's bottom.
  // Result: a tall card never leaves a row-height gap below short neighbours.
  function packMasonry(container) {
    var slots = Array.prototype.slice.call(container.children).filter(function (n) {
      // A hidden slot (a card with nothing to show, see the page's own
      // code) takes no place in the layout.
      return n.classList && n.classList.contains("deck-slot") && !n.hidden;
    });
    if (!slots.length) {
      container.style.height = "0px";
      return;
    }
    var width = container.clientWidth;
    if (width <= 0) return;
    var colW = (width - GAP * (COLUMNS - 1)) / COLUMNS;
    // Below ~560px a span-4/6 card would be under 180px wide — unusably
    // cramped. Stack every card full-width instead (mirrors the CSS grids'
    // single-column phone breakpoint).
    var forceFull = width < 560;
    // A single-number tile (span 3) needs only half of that, so those go two
    // to a row instead of filling the first screen one by one.
    function spanOf(slot) {
      var span = Math.max(1, Math.min(COLUMNS, +slot.dataset.span || 4));
      if (!forceFull) return span;
      var tile = slot.firstElementChild;
      return span <= 3 && width >= 300 && tile && tile.classList.contains("kpi") ? COLUMNS / 2 : COLUMNS;
    }

    // First pass: set widths and clear explicit heights so natural height is
    // measured (a fixed-height card gets its own height straight away).
    slots.forEach(function (slot) {
      var span = spanOf(slot);
      slot.style.width = (span * colW + (span - 1) * GAP) + "px";
      slot.style.height = HEIGHTS[slot.dataset.h] ? HEIGHTS[slot.dataset.h] + "px" : "";
    });
    // Force layout flush before measuring.
    // eslint-disable-next-line no-unused-expressions
    container.offsetHeight;

    // Second pass: group left-to-right into logical rows
    var rows = [];
    var currentRow = [];
    var currentCol = 0;

    slots.forEach(function (slot) {
      var span = spanOf(slot);

      // Wrap to next row if this card exceeds remaining columns
      if (currentCol > 0 && currentCol + span > COLUMNS) {
        rows.push(currentRow);
        currentRow = [];
        currentCol = 0;
      }
      
      var fixedH = HEIGHTS[slot.dataset.h] || 0;
      var naturalH = fixedH || slot.offsetHeight;
      currentRow.push({ slot: slot, span: span, height: naturalH, fixed: !!fixedH, col: currentCol });
      currentCol += span;
    });
    if (currentRow.length > 0) {
      rows.push(currentRow);
    }

    // Third pass: position cards with equalized row heights. Every card in a
    // row takes the tallest one's height, a fixed-height card too (its chip
    // sets the least it gets), so a row never ends in a ragged edge.
    var cumTop = 0;
    rows.forEach(function (row) {
      var maxH = 0;
      row.forEach(function (p) { if (p.height > maxH) maxH = p.height; });
      row.forEach(function (p) {
        p.slot.style.left   = (p.col * (colW + GAP)) + "px";
        p.slot.style.top    = cumTop + "px";
        p.slot.style.height = maxH + "px";
      });
      cumTop += maxH + GAP;
    });

    container.style.height = Math.max(0, cumTop - GAP) + "px";
  }

  // Pointer-events drag-reorder. Lifts the dragged slot (CSS class) and walks
  // the deck to find the slot whose midpoint the pointer is currently over.
  function attachPointerDrag(slot, grip, ondrop) {
    var dragging = false;
    var startX = 0, startY = 0;
    var pointerId = null;
    var ghost = null;
    var lastTargetId = null;
    var rectCache = null;

    function buildRectCache() {
      var deck = slot.parentNode;
      var children = Array.prototype.slice.call(deck.children).filter(function (n) {
        return n.classList && n.classList.contains("deck-slot");
      });
      rectCache = children.map(function (s) {
        var r = s.getBoundingClientRect();
        return { id: s.dataset.id, x: r.left + r.width / 2, y: r.top + r.height / 2, el: s };
      });
    }

    function onMove(e) {
      if (!dragging) {
        var dx = e.clientX - startX, dy = e.clientY - startY;
        if (Math.abs(dx) + Math.abs(dy) < 4) return;
        dragging = true;
        slot.classList.add("dragging");
        document.body.classList.add("deck-dragging");
        buildRectCache();
        // Create the ghost label
        ghost = document.createElement("div");
        ghost.className = "deck-ghost";
        ghost.textContent = slot.dataset.title || edT("editableDeck.card");
        document.body.appendChild(ghost);
      }
      if (ghost) {
        ghost.style.left = e.clientX + "px";
        ghost.style.top  = e.clientY + "px";
      }
      var best = null, bestDist = Infinity;
      for (var i = 0; i < rectCache.length; i++) {
        var r = rectCache[i];
        if (r.id === slot.dataset.id) continue;
        var d = Math.hypot(e.clientX - r.x, e.clientY - r.y);
        if (d < bestDist) { bestDist = d; best = r; }
      }
      // Only flag as a drop target when reasonably close (within thumb height).
      var threshold = THUMB_HEIGHT * 1.2;
      var newTargetId = (best && bestDist < threshold) ? best.id : null;
      if (newTargetId !== lastTargetId) {
        rectCache.forEach(function (r) { r.el.classList.remove("dropover"); });
        if (newTargetId && best) best.el.classList.add("dropover");
        lastTargetId = newTargetId;
      }
      e.preventDefault();
    }

    function onUp() {
      grip.removeEventListener("pointermove", onMove);
      grip.removeEventListener("pointerup", onUp);
      grip.removeEventListener("pointercancel", onUp);
      if (pointerId !== null) {
        try { grip.releasePointerCapture(pointerId); } catch (e) {}
        pointerId = null;
      }
      if (ghost) { ghost.parentNode.removeChild(ghost); ghost = null; }
      document.body.classList.remove("deck-dragging");
      slot.classList.remove("dragging");
      Array.prototype.forEach.call(slot.parentNode.children, function (n) {
        n.classList && n.classList.remove("dropover");
      });
      if (dragging && lastTargetId) ondrop(lastTargetId);
      dragging = false;
      lastTargetId = null;
      rectCache = null;
    }

    // Pointer Events (preferred, single API for mouse / touch / pen) with
    // a mousedown fallback for older browsers — captive-portal clients on
    // 2014-era Android stock browsers don't ship PointerEvent.  We only
    // wire one of the two paths to avoid a double-fire on modern browsers.
    if ("PointerEvent" in window) {
      grip.addEventListener("pointerdown", function (e) {
        if (e.button && e.button !== 0) return;
        startX = e.clientX; startY = e.clientY;
        pointerId = e.pointerId;
        try { grip.setPointerCapture(e.pointerId); } catch (err) {}
        grip.addEventListener("pointermove", onMove);
        grip.addEventListener("pointerup", onUp);
        grip.addEventListener("pointercancel", onUp);
      });
    } else {
      // Mouse-only fallback.  No touch support here — phones without
      // PointerEvent are vanishingly rare, and span chips / hide / library
      // tray still work for them.
      grip.addEventListener("mousedown", function (e) {
        if (e.button !== 0) return;
        startX = e.clientX; startY = e.clientY;
        function moveBridge(ev) { onMove(ev); }
        function upBridge() {
          document.removeEventListener("mousemove", moveBridge);
          document.removeEventListener("mouseup", upBridge);
          onUp();
        }
        document.addEventListener("mousemove", moveBridge);
        document.addEventListener("mouseup", upBridge);
      });
    }
  }

  // ── Deck instance ──────────────────────────────────────────────────────────
  function mount(opts) {
    var pageId    = opts.pageId;
    var container = opts.container;
    var registry  = opts.registry;
    var defaults  = opts.defaults;
    var toolbarSlot = opts.toolbar; // element to inject Customise/Done/Reset into
    var editingHooks = opts.onEdit || function () {}; // notified when editing toggles
    // groupBy(cardId) -> { key, label, sub?, icon? } or null (ungrouped).
    // When on, live mode gathers each group's cards behind one heading row,
    // groups in the order their first card has; the saved order is untouched.
    var groupBy = typeof opts.groupBy === "function" ? opts.groupBy : null;
    // toolbarExtra() -> an element shown in the toolbar while customising
    // (the Overview's auto-refresh), or null.
    var toolbarExtra = typeof opts.toolbarExtra === "function" ? opts.toolbarExtra : null;

    var cards = loadCards(pageId, defaults, registry);
    var grouped = groupBy ? loadFlag(pageId, "group") : false;
    var editing = false;
    var resizeObserver = null;

    function persist() { saveCards(pageId, cards); }

    function visibleCards() {
      return cards.filter(function (c) { return !c.hidden; });
    }

    function findCard(id) {
      for (var i = 0; i < cards.length; i++) if (cards[i].id === id) return cards[i];
      return null;
    }

    function moveCard(fromId, toId) {
      if (fromId === toId) return;
      var fromIdx = -1, toIdx = -1;
      for (var i = 0; i < cards.length; i++) {
        if (cards[i].id === fromId) fromIdx = i;
        if (cards[i].id === toId)   toIdx   = i;
      }
      if (fromIdx < 0 || toIdx < 0) return;
      var item = cards.splice(fromIdx, 1)[0];
      cards.splice(toIdx, 0, item);
      persist();
      render();
    }

    function setSpan(id, span) {
      var c = findCard(id); if (!c) return;
      c.span = span; persist(); render();
    }
    function setHeight(id, h) {
      var c = findCard(id); if (!c) return;
      if (h) c.h = h; else delete c.h;
      persist(); render();
    }
    function setHidden(id, h) {
      var c = findCard(id); if (!c) return;
      c.hidden = h; persist(); render();
    }
    function addCard(id, span) {
      if (findCard(id)) return;
      cards.push({ id: id, span: span || 4 });
      persist(); render();
    }
    function resetLayout() {
      cards = defaults.map(function (d) { return { id:d.id, span:d.span }; });
      persist(); render();
    }

    function renderToolbar() {
      if (!toolbarSlot) return;
      toolbarSlot.innerHTML = "";
      if (!editing) {
        var btn = document.createElement("button");
        btn.type = "button";
        btn.className = "btn deck-customise-btn";
        btn.innerHTML = '<span data-icon="sliders-horizontal"></span> ' + esc(edT("editableDeck.customise"));
        btn.addEventListener("click", function () {
          editing = true; renderToolbar(); render(); editingHooks(true);
        });
        toolbarSlot.appendChild(btn);
      } else {
        var badge = document.createElement("span");
        badge.className = "badge acc mono deck-editing-badge";
        badge.textContent = edT("editableDeck.editingBadge");
        var reset = document.createElement("button");
        reset.type = "button";
        reset.className = "btn";
        reset.innerHTML = '<span data-icon="rotate-ccw"></span> ' + esc(edT("editableDeck.reset"));
        reset.addEventListener("click", function () {
          // Snapshot current layout, reset immediately, give the user an
          // 8 s undo window via the standard toast helper.
          var snapshot = cards.map(function (c) { return { id:c.id, span:c.span, h:c.h, hidden:c.hidden }; });
          resetLayout();
          if (typeof showUndoToast === "function") {
            showUndoToast(
              edT("editableDeck.layoutReset"),
              edT("editableDeck.layoutResetHint"),
              function () {
                cards = snapshot;
                persist(); render();
              }
            );
          }
        });
        var grp = null;
        if (groupBy) {
          grp = document.createElement("button");
          grp.type = "button";
          grp.className = "btn" + (grouped ? " active" : "");
          grp.setAttribute("aria-pressed", grouped ? "true" : "false");
          grp.innerHTML = '<span data-icon="layers"></span> ' + esc(edT(opts.groupLabel || "editableDeck.group"));
          grp.addEventListener("click", function () {
            grouped = !grouped;
            saveFlag(pageId, "group", grouped);
            renderToolbar();
          });
        }
        var done = document.createElement("button");
        done.type = "button";
        done.className = "btn primary";
        done.innerHTML = '<span data-icon="check"></span> ' + esc(edT("common.done"));
        done.addEventListener("click", function () {
          editing = false; renderToolbar(); render(); editingHooks(false);
        });
        toolbarSlot.appendChild(badge);
        var extra = toolbarExtra ? toolbarExtra() : null;
        if (extra) toolbarSlot.appendChild(extra);
        if (grp) toolbarSlot.appendChild(grp);
        toolbarSlot.appendChild(reset);
        toolbarSlot.appendChild(done);
      }
      reIcons(toolbarSlot);
    }

    // Live-mode sequence: the visible cards, or with grouping on, each group's
    // cards together behind a { head } entry (ungrouped cards get no heading).
    function liveOrder() {
      var vis = visibleCards().filter(function (c) { return registry[c.id]; });
      if (!grouped || !groupBy) return vis;
      var order = [], byKey = {};
      vis.forEach(function (c) {
        var g = groupBy(c.id);
        var key = g ? "g:" + g.key : "u:" + c.id;
        if (!byKey[key]) { byKey[key] = { g: g, cards: [] }; order.push(key); }
        byKey[key].cards.push(c);
      });
      var out = [];
      order.forEach(function (key) {
        var b = byKey[key];
        if (b.g) out.push({ head: b.g });
        out.push.apply(out, b.cards);
      });
      return out;
    }

    function renderLive() {
      // Disconnect any previous resize observer
      if (resizeObserver) { try { resizeObserver.disconnect(); } catch (e) {} resizeObserver = null; }
      container.classList.remove("editing");
      container.classList.add("deck", "live");
      container.classList.toggle("grouped", !!(grouped && groupBy));
      container.innerHTML = "";

      liveOrder().forEach(function (card) {
        if (card.head) {
          var head = document.createElement("div");
          head.className = "deck-slot deck-group-head";
          head.dataset.span = COLUMNS;
          head.innerHTML =
            '<span data-icon="' + esc(card.head.icon || "layers") + '"></span>' +
            '<span class="deck-group-label">' + esc(card.head.label) + '</span>' +
            (card.head.sub ? '<span class="deck-group-sub">' + esc(card.head.sub) + '</span>' : "");
          container.appendChild(head);
          return;
        }
        var meta = registry[card.id]; if (!meta) return;
        var slot = document.createElement("div");
        slot.className = "deck-slot";
        slot.dataset.id = card.id;
        slot.dataset.span = card.span;
        if (HEIGHTS[card.h]) slot.dataset.h = card.h;
        slot.dataset.title = metaTitle(meta);
        var content = meta.render(card);
        if (typeof content === "string") slot.innerHTML = content;
        else if (content instanceof Node) slot.appendChild(content);
        container.appendChild(slot);
      });
      reIcons(container);

      // Pack now, and re-pack on container/card size changes.
      packMasonry(container);
      if (typeof ResizeObserver !== "undefined") {
        var pending = false;
        var schedule = function () {
          if (pending) return;
          pending = true;
          requestAnimationFrame(function () { pending = false; packMasonry(container); });
        };
        resizeObserver = new ResizeObserver(schedule);
        resizeObserver.observe(container);
        Array.prototype.forEach.call(container.children, function (n) {
          resizeObserver.observe(n);
        });
      } else {
        // Old browsers without ResizeObserver: fall back to a window resize
        // listener.  Wrap it in a fake-observer shim so the existing
        // disconnect() path in renderLive() / renderEditing() removes it
        // cleanly — without this the handler accumulates on every render
        // and leaks (gemini review PR #108).
        var handleResize = function () { packMasonry(container); };
        window.addEventListener("resize", handleResize);
        resizeObserver = {
          disconnect: function () { window.removeEventListener("resize", handleResize); },
        };
      }
    }

    function renderEditing() {
      if (resizeObserver) { try { resizeObserver.disconnect(); } catch (e) {} resizeObserver = null; }
      container.classList.add("deck", "editing");
      container.classList.remove("live", "grouped");
      container.innerHTML = "";
      container.style.height = ""; // let CSS grid drive the height
      container.style.position = "";

      var grid = document.createElement("div");
      grid.className = "deck-edit-grid";

      visibleCards().forEach(function (card) {
        var meta = registry[card.id]; if (!meta) return;
        var slot = document.createElement("div");
        slot.className = "deck-slot deck-thumb span-" + card.span;
        slot.dataset.id = card.id;
        slot.dataset.span = card.span;
        slot.dataset.title = metaTitle(meta);

        var chrome = document.createElement("div");
        chrome.className = "thumb-chrome";

        var grip = document.createElement("span");
        grip.className = "edit-grip";
        grip.title = edT("editableDeck.dragToReorder");
        grip.innerHTML = '<span data-icon="grip-vertical"></span>';
        chrome.appendChild(grip);

        var spans = document.createElement("span");
        spans.className = "edit-spans";
        ALLOWED_SPANS.forEach(function (s) {
          var b = document.createElement("button");
          b.type = "button";
          b.className = "edit-span" + (card.span === s ? " active" : "");
          b.textContent = s;
          b.title = edT("editableDeck.setWidthTo", { n: s });
          b.addEventListener("click", function () { setSpan(card.id, s); });
          spans.appendChild(b);
        });
        chrome.appendChild(spans);

        var hide = document.createElement("button");
        hide.type = "button";
        hide.className = "edit-hide";
        hide.title = edT("editableDeck.hideCard");
        hide.innerHTML = '<span data-icon="eye-off"></span>';
        hide.addEventListener("click", function () { setHidden(card.id, true); });
        chrome.appendChild(hide);

        slot.appendChild(chrome);

        var body = document.createElement("div");
        body.className = "thumb-body";
        body.innerHTML =
          (meta.icon ? '<span data-icon="' + esc(meta.icon) + '"></span>' : "") +
          '<span class="thumb-title">' + esc(metaTitle(meta)) + '</span>';
        var heights = document.createElement("span");
        heights.className = "edit-spans edit-heights";
        heights.title = edT("editableDeck.height");
        var curH = HEIGHTS[card.h] ? card.h : "";
        HEIGHT_KEYS.forEach(function (k) {
          var b = document.createElement("button");
          b.type = "button";
          b.className = "edit-span" + (curH === k ? " active" : "");
          b.textContent = k || "A";
          b.title = k ? edT("editableDeck.setHeightTo", { n: k, px: HEIGHTS[k] })
                      : edT("editableDeck.autoHeight");
          b.addEventListener("click", function () { setHeight(card.id, k); });
          heights.appendChild(b);
        });
        body.appendChild(heights);
        slot.appendChild(body);

        attachPointerDrag(slot, grip, function (toId) { moveCard(card.id, toId); });

        grid.appendChild(slot);
      });
      container.appendChild(grid);

      // ── Tray ────────────────────────────────────────────────────────────────
      var tray = document.createElement("div");
      tray.className = "deck-tray";

      var hidden = cards.filter(function (c) { return c.hidden; });
      var presentIds = {};
      cards.forEach(function (c) { presentIds[c.id] = true; });
      var available = Object.keys(registry).filter(function (id) { return !presentIds[id]; });

      tray.innerHTML =
        '<div class="deck-tray-section">' +
          '<div class="deck-tray-eyebrow">' + esc(edT("editableDeck.hiddenEyebrow", { n: hidden.length })) + '</div>' +
          (hidden.length === 0
            ? '<div class="deck-tray-hint">' + esc(edT("editableDeck.allCardsVisibleHint")) + '</div>'
            : '<div class="deck-tray-chips" data-role="hidden"></div>') +
        '</div>' +
        '<div class="deck-tray-section">' +
          '<div class="deck-tray-eyebrow">' + esc(edT("editableDeck.addCardEyebrow", { n: available.length })) + '</div>' +
          (available.length === 0
            ? '<div class="deck-tray-hint">' + esc(edT("editableDeck.everyCardOnPageHint")) + '</div>'
            : '<div class="deck-tray-chips" data-role="library"></div>') +
        '</div>';
      container.appendChild(tray);

      function chip(id, meta, action) {
        var b = document.createElement("button");
        b.type = "button";
        b.className = "deck-chip";
        b.innerHTML =
          (meta.icon ? '<span data-icon="' + esc(meta.icon) + '"></span>' : "") +
          '<span>' + esc(metaTitle(meta)) + '</span>' +
          '<span class="deck-chip-add"><span data-icon="plus"></span></span>';
        b.addEventListener("click", action);
        return b;
      }

      var hiddenWrap = tray.querySelector('[data-role="hidden"]');
      if (hiddenWrap) {
        hidden.forEach(function (c) {
          var meta = registry[c.id]; if (!meta) return;
          hiddenWrap.appendChild(chip(c.id, meta, function () { setHidden(c.id, false); }));
        });
      }
      var libWrap = tray.querySelector('[data-role="library"]');
      if (libWrap) {
        available.forEach(function (id) {
          var meta = registry[id]; if (!meta) return;
          libWrap.appendChild(chip(id, meta, function () { addCard(id, 4); }));
        });
      }

      reIcons(container);
    }

    function render() {
      if (editing) renderEditing(); else renderLive();
    }

    renderToolbar();
    render();

    return {
      render: render,
      isEditing: function () { return editing; },
      setEditing: function (v) {
        editing = !!v; renderToolbar(); render(); editingHooks(editing);
      },
      repack: function () { if (!editing) packMasonry(container); },
      reloadCards: function () {
        cards = loadCards(pageId, defaults, registry);
        render();
      },
    };
  }

  window.EditableDeck = { mount: mount };

})();
