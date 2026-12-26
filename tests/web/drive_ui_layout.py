"""drive_ui_layout.py — the pages on a phone, the dialogs from the keyboard,
and the words a rule, a file and an "Auto" card use.

    python3 tests/web/mock_device.py 8765 &
    python3 tests/web/drive_ui_layout.py
"""
import json
import os
import re
import sys
import time

from playwright.sync_api import sync_playwright

BASE = "http://127.0.0.1:" + os.environ.get("MOCK_PORT", "8765")
fails = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what)
    if not cond:
        fails.append(what)


NOW = int(time.time())
SENSORS = {"sensors": [
    {"id": sid, "type": typ, "name": sid.title(), "enabled": True, "status": "ok", "metrics": list(vals),
     "last_values": {m: {"v": v, "u": "", "ts": NOW, "q": 1} for m, v in vals.items()}, "last_read_ts": NOW,
     "read_interval_ms": 30000, "data_interval_ms": 30000, "periodic": False, "error_count": 0}
    for sid, typ, vals in [("inside", "bme280", {"temperature": 21.5, "humidity": 40, "pressure": 1010}),
                           ("street", "remote", {"pm25": 8.0, "pm10": 9.0})]]}
ALERTS = {"rules": [{"id": "r1", "name": "Dust in the street, long name", "enabled": True, "snooze_until": 0, "firing": True,
                     "last_fired": NOW - 900, "actions": ["toast", "mqtt"],
                     "expr": {"sensor": "street", "metric": "pm25", "op": ">", "value": 25, "duration_s": 60}}],
          "history": [{"ts": NOW - 90000, "rule_id": "gone_1", "value": 3, "outcome": "fired"},     # oldest first
                      {"ts": NOW - 5000, "rule_id": "r1", "value": 61.24, "outcome": "fired", "changed": True},
                      {"ts": NOW - 900, "rule_id": "r1", "value": 31.24, "outcome": "fired"}]}
FILES = {"files": [{"name": "2026-12-24_a_long_log_name.txt", "path": "/logs/a.txt", "isDir": False, "size": 4000, "mtime": 1798099200},
                   {"name": "old.txt", "path": "/logs/old.txt", "isDir": False, "size": 10},
                   {"name": "summer.txt", "path": "/logs/summer.txt", "isDir": False, "size": 10, "mtime": 1784106000, "utcOffset": 10800}],
         "used": 1, "total": 2, "percent": 50, "currentFile": ""}
ANSWERS = {
    "/api/sensors": SENSORS, "/api/alerts": ALERTS, "/api/alerts/toasts": [], "/api/filelist": FILES,
    "/api/platform_config": {"version": 1, "mode": "continuous", "sensors": [], "export": {}},
    "/api/status": {"device": "Collector", "version": "v5", "boot": 7, "wifi": "client", "network": "Home", "ip": "10.0.0.8",
                    "utcOffset": 7200, "time": "2026-12-24 08:00:00", "caps": {"platformMode": 1}},
    "/api/latest": {"ok": True, "items": [
        {"id": s["id"], "type": s["type"], "metric": m, "value": v["v"], "unit": "", "ts": NOW, "q": 1}
        for s in SENSORS["sensors"] for m, v in s["last_values"].items()]},
}


def answer(route):
    p = route.request.url.split("?")[0][len(BASE):]
    if p in ANSWERS:
        return route.fulfill(status=200, content_type="application/json", body=json.dumps(ANSWERS[p]))
    route.continue_()


# Controls that end past the right edge of the screen, in whatever is on show.
CUT = """() => [...document.querySelectorAll('.page.active button, .page.active input, .page.active select, .page.active .badge, .popup-overlay input, .popup-overlay select')]
  .filter(e => e.offsetParent && !e.closest('.page-actions, .seg'))
  .filter(e => { const r = e.getBoundingClientRect(), box = e.closest('.card, .popup-content'); const b = box ? box.getBoundingClientRect().right : innerWidth;
                 return r.right > Math.min(b, innerWidth) + 0.5; })
  .map(e => e.id || e.className)"""

with sync_playwright() as pw:
    browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM_PATH") or None)
    errors = []

    def opened(path, phone=False, **kw):
        ctx = browser.new_context(viewport={"width": 390, "height": 844} if phone else {"width": 1200, "height": 850},
                                  has_touch=phone, is_mobile=phone, service_workers="block", **kw)
        pg = ctx.new_page()
        pg.on("pageerror", lambda e: errors.append("%s: %s" % (path, e)))
        pg.route("**/api/**", answer)
        pg.goto(BASE + path)
        pg.wait_for_timeout(1200)
        return pg

    print("phone")
    for page in ("alerts", "overview", "files", "settings_network"):
        pg = opened("/#" + page, phone=True)
        if page == "files":
            pg.evaluate("filesToggleEdit()")
            pg.wait_for_timeout(400)
        if page == "settings_network":
            pg.evaluate("document.getElementById('net-mode').value='1'; netToggleMode()")
        cut = pg.evaluate(CUT)
        check(not cut, page + ": nothing is cut at the right edge (%s)" % cut)
        if page == "alerts":
            tops = pg.eval_on_selector_all("#alerts-deck .kpi", "l => l.map(e => Math.round(e.getBoundingClientRect().top))")
            check(tops[0] == tops[1] and tops[2] == tops[3], "alerts: the number tiles go two to a row (%s)" % tops)
            pg.click('[data-click="alEditRule"]')
            pg.wait_for_timeout(300)
            check(not pg.evaluate(CUT), "the rule editor fits the phone")
        if page == "files":
            t = pg.locator("#list tbody tr").first.inner_text()
            check("2026-12-24 10:00" in t, "files: the time of the last write, by the device's clock (%r)" % t)
            t = pg.locator("#list tbody tr", has_text="summer.txt").inner_text()
            check("2026-07-15 12:00" in t, "files: a summer file keeps its summer hour in winter (%r)" % t)
            check(pg.locator("#list .row-acts").first.evaluate("e => getComputedStyle(e).opacity") == "1",
                  "files: the buttons show without hovering")
        pg.close()

    print("words")
    pg = opened("/#alerts")
    names = pg.locator("#al-history .af-name").all_inner_texts()
    check(names == ["Dust in the street, long name"] * 2 + ["gone_1"], "the history names the rule, a deleted one by its id (%s)" % names)
    at = pg.locator("#al-history .af-time").first.inner_text()
    check(re.match(r"\d\d\.\d\d(\.\d{4})? \d\d:\d\d\s+\S", at), "with the date and time of each, and how long ago it was (%r)" % at)
    check(pg.locator("#al-history .af-val").first.inner_text() == "31.2 µg/m³", "and gives the value its unit")
    check(pg.locator("#al-history .af-val").nth(1).inner_text() == "61.24", "but not to one from before the rule changed its metric")
    check(pg.locator(".ar-expr").inner_text() == "street · PM2.5 > 25 µg/m³ · for 60 s", "a rule reads as a sentence")
    pg.evaluate("location.hash='overview'")
    pg.wait_for_timeout(800)
    auto = pg.eval_on_selector_all(".ov-sensor-pick", "l => Object.fromEntries(l.map(e => [e.dataset.cardBind, e.options[0].textContent]))")
    check(auto.get("aqi") == "Auto: street" and auto.get("environment") == "Auto: inside", "Auto says which sensor it took (%s)" % auto)
    env = pg.locator("#ov-env-pick")
    said = env.get_attribute("title")
    env.select_option("inside")
    pg.wait_for_timeout(200)
    check(said == "inside" and env.get_attribute("title") == "Assign sensor", "and a picked sensor gets the list's own hint back (%r)" % env.get_attribute("title"))
    pads = pg.eval_on_selector_all("#ov-env-kpis > .kpi", "l => l.map(e => getComputedStyle(e).padding)")
    check(pads == ["14px 14px 40px"] * 3, "the climate tiles leave room for the hour's line (%s)" % pads)
    pg.close()

    print("keyboard")
    pg = opened("/#settings_hardware")
    sel = '#page-settings_hardware [data-click="clAddSensor"]'
    pg.focus(sel)
    pg.keyboard.press("Enter")
    pg.wait_for_timeout(300)
    check(pg.evaluate("document.activeElement.dataset.type") == "bme280", "the wizard takes the focus")
    pg.keyboard.press("Tab")
    pg.keyboard.press("Enter")
    check(pg.evaluate("document.querySelector('.wiz-type-card.selected').dataset.type") == "bme688", "a type is picked with Enter")
    for _ in range(25):
        pg.keyboard.press("Tab")
    check(pg.evaluate("document.getElementById('sensorWizard').contains(document.activeElement)"), "Tab stays in the wizard")
    check(pg.eval_on_selector_all(".wiz-type-card", "l => l.every(e => e.querySelector('svg').childElementCount)"), "every type has its icon")
    pg.keyboard.press("Escape")
    check(not pg.locator("#sensorWizard").is_visible() and pg.evaluate("s => document.activeElement === document.querySelector(s)", sel),
          "Escape closes it and gives the focus back")
    pg.close()

    print("first run")
    pg = opened("/firstrun.html", locale="bg-BG", color_scheme="dark")
    check(pg.locator("h1").inner_text() == "Първоначално настройване", "opens in the browser's language")
    check(pg.input_value("#mode") == "continuous", "offers the continuous mode first")
    dark = pg.evaluate("[document.documentElement.dataset.theme, getComputedStyle(document.body).backgroundColor]")
    check(dark == ["dark", "rgb(11, 14, 18)"], "and follows the dark theme (%s)" % dark)
    pg.close()

    check(not errors, "no page errors (%s)" % errors[:3])
    browser.close()

print("\n%d failure(s)" % len(fails))
sys.exit(1 if fails else 0)
