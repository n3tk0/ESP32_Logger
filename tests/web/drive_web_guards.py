"""drive_web_guards.py — what the pages do when a read fails, and what a save
or a delete then sends.

Every case here was a way to lose something with the page looking fine:

  a failed GET /api/platform_config drew an empty sensor list, and Save wrote
  it over the real one; a failed GET /export_settings drew the defaults with
  Save active; a delete went to the storage that was open 8 s later, or to the
  internal one while the file was on the SD card, and "deleted" was reported
  for a refusal; Refresh on the Nodes page dropped unsaved edits.

And the alert rules: edit, delete, snooze and the notices in the browser.

    python3 tests/web/mock_device.py 8765 &
    python3 tests/web/drive_web_guards.py
"""
import json
import os
import sys
import time
import urllib.request
from urllib.parse import parse_qs, urlparse

from playwright.sync_api import sync_playwright

BASE = "http://127.0.0.1:" + os.environ.get("MOCK_PORT", "8765")
fails = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what)
    if not cond:
        fails.append(what)


NOW = int(time.time())
PLATFORM = {"version": 1, "mode": "continuous",
            "sensors": [{"id": "in", "type": "bme280", "enabled": True},
                        {"id": "outside", "type": "remote", "enabled": True}],
            "export": {"mqtt": {"enabled": True, "broker": "10.0.0.2", "ha_discovery": True}}}
SETTINGS = {"platform": {"mode": "continuous"},
            "network": {"wifiMode": 1, "clientSSID": "Home", "useStaticIP": False, "ntpServer": "ntp.home", "timezone": 2},
            "hardware": {"storageType": 1, "defaultStorageView": 0, "wakeupMode": 0},
            "datalog": {"prefix": "log", "folder": "/logs"}, "theme": {"mode": 0}}
STATUS = {"device": "Collector", "deviceId": "A1", "version": "v5", "boot": 7, "wifi": "client", "network": "Home",
          "ip": "10.0.0.8", "gateway": "10.0.0.1", "subnet": "255.255.255.0", "dns": "1.1.1.1", "rssi": -50,
          "time": "2026-12-24 08:00:00", "timeSource": "ntp", "caps": {"platformMode": 2}}


def sensor(sid, typ, metrics, status="ok", age=10, q=None):
    vals = {}
    for m, v, *own in metrics:
        vals[m] = {"v": v, "u": "", "ts": int(time.time()) - (own[0] if own else age)}
        if q is not None:
            vals[m]["q"] = own[1] if len(own) > 1 else q
    return {"id": sid, "type": typ, "name": sid, "enabled": True, "status": status, "metrics": [m[0] for m in metrics],
            "last_values": vals, "last_read_ts": int(time.time()), "read_interval_ms": 30000, "data_interval_ms": 30000,
            "periodic": False, "error_count": 0}


SENSORS = {"sensors": [
    sensor("dust", "sds011", [("pm25", 99.0)], status="error"),
    sensor("in", "bme280", [("temperature", 21.5), ("humidity", 40), ("pressure", 1010)]),
    # pm25 every 5 minutes, pm10 one the Collector itself calls late
    sensor("outside", "remote", [("temperature", 3.1), ("pm25", 6.0, 240, 1), ("pm10", 9.0, 240, 3)], q=1)]}
RULE = {"id": "r1", "name": "Hot", "enabled": True, "snooze_until": 0, "firing": True, "last_fired": NOW - 60,
        "expr": {"sensor": "in", "metric": "temperature", "op": ">", "value": 30, "duration_s": 60},
        "actions": ["toast", "mqtt"]}
RULE2 = dict(RULE, id="r2", name="Damp", firing=False,
             expr=dict(RULE["expr"], metric="humidity", value=70))


class Device:
    """The endpoints under test. `over` answers a path instead: (status, body)."""

    def __init__(self):
        self.over, self.calls = {}, []
        self.rules = [json.loads(json.dumps(RULE)), json.loads(json.dumps(RULE2))]
        self.toasts = []
        self.boot = 7

    def posts(self, path):
        return [c for c in self.calls if c[0] == "POST" and urlparse(c[1]).path == path]

    def gets(self, path):
        return [c for c in self.calls if c[0] == "GET" and urlparse(c[1]).path == path]

    def __call__(self, route):
        rq = route.request
        u = urlparse(rq.url)
        p, q = u.path, parse_qs(u.query)
        self.calls.append((rq.method, rq.url, rq.post_data if rq.method == "POST" else None))

        def js(body, status=200):
            route.fulfill(status=status, content_type="application/json", body=json.dumps(body))
        if p in self.over:
            o = self.over[p]
            if callable(o):
                o = o(rq, q)
            return route.abort() if o is None else js(o[1], o[0])
        if p == "/api/status":
            return js(dict(STATUS, boot=self.boot))
        if p == "/export_settings":
            return js(SETTINGS)
        if p == "/api/platform_config":
            return js(PLATFORM)
        if p == "/api/sensors":
            # As old as they are said to be now, however long the run has taken.
            late = int(time.time()) - NOW
            d = json.loads(json.dumps(SENSORS))
            for s in d["sensors"]:
                s["last_read_ts"] += late
                for v in s["last_values"].values():
                    v["ts"] += late
            return js(d)
        if p == "/api/latest":
            return js({"ok": True, "items": [
                {"id": s["id"], "type": s["type"], "metric": m, "value": v["v"], "unit": "", "ts": v["ts"], "q": v.get("q", 1)}
                for s in SENSORS["sensors"] for m, v in s["last_values"].items()]})
        if p == "/api/filelist":
            st = q.get("storage", [""])[0]
            return js({"files": [{"name": "a.txt", "path": "/logs/a.txt", "size": 10},
                                 {"name": "cur.txt", "path": "/logs/cur.txt", "size": 10}] if st else [],
                       "used": 1, "total": 2, "percent": 50, "currentFile": "/logs/cur.txt"})
        if p in ("/delete", "/restart", "/save_platform", "/api/platform_reload", "/save_network"):
            return js({"ok": True})
        if p == "/download":
            return route.fulfill(status=200, content_type="text/plain", body="")
        if p == "/api/sparks":
            return js({"series": [{"sensor": x.split(":")[0], "metric": x.split(":")[1], "v": [1, 2, 3]}
                                  for x in q["s"][0].split(",")]})
        if p == "/api/alerts" and rq.method == "GET":
            return js({"rules": self.rules, "history": [{"ts": NOW - 60, "rule_id": "r1", "value": 31.2, "outcome": "fired"}]})
        if p == "/api/alerts":
            self.rules = [dict(r, firing=False, last_fired=0) for r in json.loads(rq.post_data)["rules"]]
            return js({"ok": True})
        if p == "/api/alerts/snooze":
            return js({"ok": True})
        if p == "/api/alerts/toasts":
            out, self.toasts = self.toasts, []
            return js(out)
        return route.continue_()


with sync_playwright() as pw:
    browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM_PATH") or None)
    errors = []

    def opened(hash_, dev=None, lang="en", init=""):
        dev = dev or Device()
        ctx = browser.new_context(viewport={"width": 1280, "height": 900}, service_workers="block")
        ctx.add_init_script("try{if(!localStorage.getItem('lang'))localStorage.setItem('lang','%s')}catch(e){};%s" % (lang, init))
        pg = ctx.new_page()
        pg.on("pageerror", lambda e: errors.append("%s: %s" % (hash_, e)))
        pg.on("dialog", lambda d: d.accept())
        for pat in ("**/api/**", "**/export_settings*", "**/save_*", "**/delete?*", "**/restart*", "**/download*",
                    "**/wifi_scan*"):
            pg.route(pat, dev)
        pg.goto(BASE + "/#" + hash_)
        pg.wait_for_timeout(900)
        return pg, dev

    def disabled(pg, sel):
        return pg.eval_on_selector(sel, "e => e.disabled")

    # ── The platform config ─────────────────────────────────────────────────
    print("platform config that cannot be read")
    for page, btn in (("settings_hardware", '[data-click="clSave"]'), ("settings_corelogic", '[data-click="clSave"]'),
                      ("settings_export", '[data-click="expSave"]')):
        dev = Device()
        dev.over["/api/platform_config"] = (500, {"ok": False})
        pg, dev = opened(page, dev)
        root = "#page-" + page + " "
        check(disabled(pg, root + btn), page + ": Save is off")
        check(pg.locator(root + ".load-fail").count() == 1, page + ": and the page says why, once")
        pg.evaluate("page => page === 'settings_export' ? expSave() : clSave()", page)
        pg.wait_for_timeout(200)
        check(not dev.posts("/save_platform"), page + ": saving anyway sends nothing")
        del dev.over["/api/platform_config"]
        pg.click(root + ".load-fail button")
        pg.wait_for_timeout(600)
        check(not disabled(pg, root + btn) and pg.locator(root + ".load-fail").count() == 0,
              page + ": Try again loads it and opens Save")
        pg.close()
    dev = Device()
    dev.over["/api/platform_config"] = (404, {"ok": False})
    pg, dev = opened("settings_corelogic", dev)
    check(not disabled(pg, '#page-settings_corelogic [data-click="clSave"]'), "a device with no config file yet can save its first")
    pg.close()

    # ── /export_settings ────────────────────────────────────────────────────
    print("settings that cannot be read")
    for page in ("network", "time", "datalog", "theme", "hardware"):
        dev = Device()
        dev.over["/export_settings"] = (503, {"ok": False, "error": "busy"})
        pg, dev = opened("settings_" + page, dev)
        pg.wait_for_timeout(1500)            # a 503 is asked once more, after 1 s
        root = "#page-settings_%s " % page
        live = pg.eval_on_selector_all(root + '[data-needs~="config"]', "l => l.filter(b => !b.disabled).length")
        check(live == 0 and pg.locator(root + ".load-fail").count() == 1, page + ": Save is off and the page says why")
        if page == "hardware":
            check(pg.locator("#hw-host form").count() == 0, "hardware: no form of defaults")
        del dev.over["/export_settings"]
        pg.click(root + ".load-fail button")
        pg.wait_for_timeout(700)
        check(pg.locator(root + ".load-fail").count() == 0, page + ": Try again loads it")
        if page == "network":
            check(pg.input_value("#net-mode") == "1" and pg.input_value("#net-cSSID") == "Home", "network: with the device's values")
        pg.close()
    dev = Device()
    dev.over["/api/filelist"] = (503, {"ok": False})
    pg, dev = opened("settings_datalog", dev)
    pg.wait_for_timeout(2500)
    check(disabled(pg, '#page-settings_datalog [data-needs]'), "datalog: no file list, no Save (the current file is unknown)")
    pg.close()
    dev = Device()
    dev.over["/api/status"] = (500, {})
    pg, dev = opened("settings_device", dev)
    check(disabled(pg, '#page-settings_device [data-needs="status"]'), "device: Save is off without the status")
    pg.close()

    # ── Deletes ─────────────────────────────────────────────────────────────
    print("deletes")
    pg, dev = opened("settings_datalog")
    pg.click('#dl-files [data-click="dlDeleteFile"]')
    pg.wait_for_timeout(400)
    d = dev.posts("/delete")
    check(d and "storage=sdcard" in d[0][1], "a data log on the SD card is deleted there")
    dev.over["/delete"] = (200, {"ok": False, "error": "Delete failed"})
    pg.click('#dl-files [data-click="dlDeleteFile"]')
    pg.wait_for_timeout(400)
    check("Delete failed" in pg.locator("#toastContainer").inner_text(), "a refusal inside a 200 is reported")
    check("sdcard" in pg.locator('#dl-files a[href*="/download"]').first.get_attribute("href"), "and the download link names the card")
    pg.close()
    pg, dev = opened("files")
    pg.evaluate("filesToggleEdit()")
    pg.wait_for_timeout(300)
    pg.locator('#list [data-click="filesDelete"]').first.click()
    pg.evaluate("filesSetStorage('sdcard')")
    pg.wait_for_timeout(8700)
    d = dev.posts("/delete")
    check(d and "storage=internal" in d[0][1], "Files: the delete goes to the storage it was asked on")
    dev.over["/api/filelist"] = (500, {"ok": False, "error": "io"})
    pg.evaluate("filesRender()")
    pg.wait_for_timeout(300)
    check(pg.locator("#list .empty-state").count() == 0 and pg.locator('#list [data-click="filesRender"]').count() == 1,
          "Files: a failed list is not an empty folder")
    del dev.over["/api/filelist"]
    pg.click('#list [data-click="filesRender"]')
    pg.wait_for_timeout(300)
    check(pg.locator("#list .ftable").count() == 1, "Files: Try again reads it")

    def slow_internal(_rq, q):
        if q["storage"][0] == "internal":
            time.sleep(0.8)
            return 500, {"ok": False, "error": "late"}
        return 200, {"files": [], "used": 1, "total": 2, "percent": 50}
    pg.evaluate("filesSetStorage('sdcard')")
    pg.wait_for_timeout(300)
    dev.over["/api/filelist"] = slow_internal
    pg.evaluate("filesSetStorage('internal'); filesSetStorage('sdcard')")
    pg.wait_for_timeout(1500)
    check(pg.locator("#list .empty-state").count() == 1 and pg.locator("#list .text-danger").count() == 0,
          "Files: a late failure of the other storage does not replace the list")
    pg.close()

    # ── Nodes ───────────────────────────────────────────────────────────────
    print("nodes")
    dev = Device()
    espnow = json.load(urllib.request.urlopen(BASE + "/api/espnow/status"))
    dev.over["/api/espnow/status"] = (200, dict(espnow, offline_intervals=3))
    pg, dev = opened("settings_nodes", dev)
    pg.fill("#nd-offline-iv", "9")
    pg.evaluate("nodesRefresh()")
    pg.wait_for_timeout(500)
    check(pg.input_value("#nd-offline-iv") == "9" and not pg.eval_on_selector("#nd-savebar", "e => e.hidden"),
          "Refresh keeps what is typed and not saved")
    pg.evaluate("nodesDiscard()")
    pg.wait_for_timeout(500)
    check(pg.input_value("#nd-offline-iv") != "9" and pg.eval_on_selector("#nd-savebar", "e => e.hidden"), "Discard drops it")
    dev.over["/api/espnow/status"] = dev.over["/api/remote/status"] = (500, {})
    n = pg.locator("#nd-rows .node-row").count()
    pg.evaluate("nodesRefresh()")
    pg.wait_for_timeout(500)
    check(n > 0 and pg.locator("#nd-rows .node-row").count() == n, "a failed Refresh keeps the last list")
    pg.close()
    dev = Device()
    dev.over["/api/espnow/status"] = dev.over["/api/remote/status"] = (500, {})
    pg, dev = opened("settings_nodes", dev)
    check(pg.locator('#nd-rows [data-click="nodesRefresh"]').count() == 1 and "paired yet" not in pg.locator("#nd-rows").inner_text(),
          "no answer is not 'no nodes'")
    pg.close()

    # ── Sensors and Overview ────────────────────────────────────────────────
    print("sensors")
    pg, dev = opened("sensors")
    pg.wait_for_timeout(400)
    stale = pg.eval_on_selector_all("#sensors-grid .sensor.stale", "l => l.map(e => e.dataset.sid + '/' + e.querySelector('.s-name').title)")
    check(stale == ["outside/pm10"], "only the metric the Collector calls late is stale (%s)" % stale)
    asked = [x for c in dev.gets("/api/sparks") for x in parse_qs(urlparse(c[1]).query)["s"][0].split(",")]
    check(len(dev.gets("/api/sparks")) <= 2 and len(asked) == len(set(asked)) and not dev.gets("/api/data"),
          "the sparklines are asked for together, each series once (%s)" % asked)
    pg.select_option("#sc-sensor", "in")
    pg.wait_for_timeout(600)
    opts = pg.eval_on_selector_all("#sc-metric option", "l => l.map(o => o.textContent)")
    check("Temperature" in opts, "the chart's metrics have names (%s)" % opts)
    check(any("sensor=in" in c[1] for c in dev.gets("/api/data")), "and picking a sensor draws its first one")
    pg.close()
    dev = Device()
    dev.over["/api/sensors"] = (500, {})
    pg, dev = opened("sensors", dev)
    t = pg.locator("#sensors-msg").inner_text()
    check("did not answer" in t and "No sensors" not in t, "no answer is not 'no sensors' (%r)" % t)
    pg.close()
    pg, dev = opened("overview")
    pg.wait_for_timeout(600)
    check(pg.locator("#aqi-pm25v").inner_text().startswith("6"), "AQI on Auto passes over a sensor in error (%s)" % pg.locator("#aqi-pm25v").inner_text())
    sub = pg.locator("#ov-sub").inner_text()
    check("2 sensors" in sub and "1 not reporting" in sub, "the subtitle counts the ones reporting (%s)" % sub)
    pg.close()

    # ── Navigation, timers, restart ─────────────────────────────────────────
    print("navigation")
    pg, dev = opened("settings")

    def slow(route):
        time.sleep(0.8)
        route.continue_()
    pg.route("**/pages/settings_theme.html", slow)
    pg.evaluate("location.hash='settings_theme'")
    pg.wait_for_timeout(50)
    pg.evaluate("location.hash='sensors'")
    pg.wait_for_timeout(1500)
    check(pg.eval_on_selector(".page.active", "e => e.id") == "page-sensors", "a page that arrives late does not take over")
    pg.route("**/pages/settings_time.html", lambda r: r.abort())
    pg.evaluate("location.hash='settings_time'")
    pg.wait_for_timeout(500)
    check(pg.evaluate("location.hash") == "#settings" and pg.locator("#toastContainer .toast").count() > 0, "a page that does not load says so")
    pg.close()
    pg, dev = opened("logs")
    n = len(dev.gets("/download"))
    pg.wait_for_timeout(500)
    check(n and len(dev.gets("/download")) == n, "an empty log file is read once, not in a loop (%d)" % n)
    pg.close()
    pg, dev = opened("sensors", init="if(!sessionStorage.x){sessionStorage.x=1;localStorage.setItem('accent','green');localStorage.setItem('density','compact')}")
    check(pg.evaluate("document.documentElement.dataset.accent + localStorage.getItem('accentColor') + localStorage.getItem('uiDensity') + localStorage.getItem('accent')")
          == "greengreencompactnull", "the topbar's old colour and density are carried over to the one setting")
    pg.evaluate("setAccent('amber')")
    pg.reload()
    pg.wait_for_timeout(500)
    check(pg.evaluate("document.documentElement.dataset.accent") == "amber", "and the topbar's choice survives a reload")
    pg.close()
    pg, dev = opened("settings_network")
    pg.check("#staticCheck", force=True)
    pg.fill("#net-ip2", "10.0.0.99")
    pg.uncheck("#staticCheck", force=True)
    pg.check("#staticCheck", force=True)
    check(pg.input_value("#net-ip2") == "10.0.0.99", "a typed static address survives switching it off and on")
    dev.over["/wifi_scan_start"] = (500, {})
    pg.evaluate("netScanWifi()")
    pg.wait_for_timeout(400)
    check("did not start" in pg.locator("#wifiList").inner_text(), "a scan that does not start says so")
    # Trying another network takes a client Collector off its own for a while.
    polls = {"n": 0}

    def wifi_test(rq, _q):
        if rq.method == "POST":
            return 202, {"ok": True}
        polls["n"] += 1
        return None if polls["n"] < 4 else (200, {"state": "success", "rssi": -55, "ip": "10.0.0.9"})
    dev.over["/api/modules/wifi/test"] = wifi_test
    pg.fill("#net-cSSID", "Other")
    pg.evaluate("netTestWifi()")
    pg.wait_for_timeout(4000)
    t = pg.locator("#net-testResult").inner_text()
    check("10.0.0.9" in t, "a WiFi test survives the device being off the network (%r)" % t)
    pg.close()
    pg, dev = opened("sensors")
    away = {"n": 0}

    def status(_rq, _q):
        away["n"] += 1
        if away["n"] < 3:
            return None
        return 200, dict(STATUS, boot=8)
    pg.evaluate("showPopup('restartPopup')")
    dev.over["/api/status"] = status
    pg.evaluate("window.__same = 1; confirmRestart()")
    pg.wait_for_timeout(3500)
    check(len(dev.posts("/restart")) == 1, "Restart is sent at once")
    check(pg.evaluate("window.__same") == 1 and pg.locator("#restartPopup").is_visible(), "and the page waits while the device is away")
    pg.wait_for_function("!window.__same", timeout=20000)
    check(away["n"] >= 3, "it reloads once a new boot answers")
    pg.close()

    pg, dev = opened("sensors")
    dev.over["/restart"] = (429, {"ok": False})
    pg.evaluate("showPopup('restartPopup')")
    asks = pg.locator("#restartPopup").inner_text()
    pg.evaluate("confirmRestart()")
    pg.wait_for_timeout(500)
    check(not pg.locator("#restartPopup").is_visible() and "429" in pg.locator("#toastContainer").inner_text(),
          "a refused restart says so")
    pg.evaluate("showPopup('restartPopup')")
    check(pg.locator("#restartPopup").inner_text() == asks and pg.locator("#rPopButtons button").first.is_visible()
          and not pg.locator("#rPopProgress").is_visible(), "and the dialog asks again the next time")
    dev.over["/restart"] = (200, {"ok": True})
    dev.over["/api/status"] = (200, {"ok": False, "error": "busy"})
    pg.evaluate("window.__same = 1; confirmRestart()")
    pg.wait_for_timeout(4500)
    check(pg.evaluate("window.__same") == 1, "an answer without a boot count is not a new boot")
    pg.close()

    # ── Alerts ──────────────────────────────────────────────────────────────
    print("alerts")
    pg, dev = opened("overview")
    check(pg.locator("#topbar-alert-badge").inner_text() == "1", "the bell counts the rules firing")
    pg.click("#bellBtn")
    pg.wait_for_timeout(500)
    check(pg.eval_on_selector(".page.active", "e => e.id") == "page-alerts", "and opens Alerts")
    row = '.alert-rule[data-id="r1"] '
    # Another tab adds a rule: an edit here must not lose it.
    dev.rules.append(dict(json.loads(json.dumps(RULE2)), id="r3", name="Other tab"))
    pg.click(row + '[data-click="alEditRule"]')
    pg.wait_for_timeout(300)
    check(pg.input_value("#rule-name") == "Hot" and pg.input_value(".rc-sensor") == "in"
          and pg.input_value(".rc-metric") == "temperature" and pg.input_value(".rc-value") == "30"
          and pg.is_checked("#rule-act-mqtt"), "the pencil opens the rule as it is")
    pg.fill(".rc-value", "28")
    pg.click("#rule-save")
    pg.wait_for_timeout(500)
    sent = json.loads(dev.posts("/api/alerts")[-1][2])["rules"]
    check([r["id"] for r in sent] == ["r1", "r2", "r3"] and sent[0]["expr"]["value"] == 28,
          "Save changes that rule and keeps the others, a newer one included")
    check("firing" not in sent[0], "and sends settings, not live state")
    pg.select_option(row + "select[data-snooze]", "8")
    pg.wait_for_timeout(400)
    sn = json.loads(dev.posts("/api/alerts/snooze")[-1][2])
    check(sn["rule_id"] == "r1" and abs(sn["until_ts"] - time.time() - 8 * 3600) < 60, "Snooze sends the rule and the hour")
    pg.click(row + '[data-click="alWakeRule"]')
    pg.wait_for_timeout(400)
    check(json.loads(dev.posts("/api/alerts/snooze")[-1][2])["until_ts"] == 0, "and can be ended")
    pg.click('.alert-rule[data-id="r2"] [data-click="alDeleteRule"]')
    pg.wait_for_timeout(500)
    check([r["id"] for r in dev.rules] == ["r1", "r3"] and pg.locator(".alert-rule").count() == 2, "the bin deletes one rule")
    # "busy" is a 200 with no rules in it.
    n = len(dev.posts("/api/alerts"))
    keep, dev.rules = dev.rules, []
    dev.over["/api/alerts"] = lambda rq, q: (200, {"ok": False, "error": "busy", "rules": [], "history": []})
    pg.click('.alert-rule[data-id="r3"] [data-click="alDeleteRule"]')
    pg.wait_for_timeout(500)
    check(len(dev.posts("/api/alerts")) == n, "a busy device's empty list is never written back")
    del dev.over["/api/alerts"]
    dev.rules = keep
    pg.close()
    dev = Device()
    dev.toasts = [{"rule_id": "r1", "name": "Hot", "value": 31.25, "ts": NOW}]
    pg, dev = opened("sensors", dev, init="var si=setInterval;window.setInterval=function(f,t){return si(f,t===30000?500:t)}")
    pg.wait_for_timeout(1500)
    t = pg.locator("#toastContainer").inner_text()
    check("Hot" in t and "31.3 °C" in t, "an alert shows in the browser on any page (%r)" % t)
    pg.close()
    dev = Device()
    dev.rules = []
    pg, dev = opened("sensors", dev, init="var si=setInterval;window.setInterval=function(f,t){return si(f,t===30000?300:t)}")
    pg.wait_for_timeout(1200)
    check(not dev.gets("/api/alerts/toasts"), "with no rule nothing is polled")
    pg.close()
    dev = Device()
    dev.over["/api/alerts"] = (503, {"ok": False, "error": "busy"})
    pg, dev = opened("sensors", dev, init="var si=setInterval;window.setInterval=function(f,t){return si(f,t===30000?500:t)}")
    check(not pg.locator("#topbar-alert-badge").is_visible(), "a busy device: no bell count yet")
    del dev.over["/api/alerts"]
    pg.wait_for_timeout(1500)
    check(pg.locator("#topbar-alert-badge").inner_text() == "1", "and the bell comes back by itself")
    pg.close()
    # Escape gives the focus back to the pencil, inside the list; the list must
    # still follow the device, and keep the focus where it was.
    pg, dev = opened("alerts", Device(), init="var si=setInterval;window.setInterval=function(f,t){return si(f,t===30000?500:t)}")
    pg.wait_for_timeout(500)
    pg.click(row + '[data-click="alEditRule"]')
    pg.wait_for_timeout(300)
    pg.keyboard.press("Escape")
    on_pencil = "document.activeElement.dataset.click === 'alEditRule' && document.activeElement.isConnected"
    check(pg.evaluate(on_pencil), "Escape gives the focus back to the pencil")
    dev.rules[0]["name"] = "Hotter"
    dev.toasts = [{"rule_id": "r1", "name": "Hot", "value": 31.25, "ts": NOW}]
    pg.wait_for_timeout(1500)
    check(pg.locator(row + ".ar-name").inner_text() == "Hotter", "and the list still follows the device")
    check(pg.evaluate(on_pencil), "without taking the focus")
    pg.close()
    dev = Device()
    pg, dev = opened("alerts", dev)
    # Read in the same breath as the click: the list's answer cannot come between.
    early = pg.evaluate("""() => {
      document.querySelector('.alert-rule[data-id=r1] [data-click=alEditRule]').click();
      return document.getElementById('rule-save').disabled; }""")
    pg.wait_for_timeout(1200)
    check(early and not disabled(pg, "#rule-save"), "a rule cannot be saved before the sensor list is in")
    pg.close()

    print("several conditions, and changes")
    AIR = {"temperature": 14.0, "humidity": 60.0, "pressure": 1008.0, "dew_point": 6.4}
    yard = [{"id": i, "type": t, "name": n, "enabled": True, "status": "ok", "metrics": list(AIR), "last_read_ts": NOW,
             "last_values": {m: {"v": v, "u": "", "ts": NOW, "q": 1} for m, v in AIR.items()}, "error_count": 0}
            for i, t, n in (("hall", "bme280", "Hall"), ("yard", "remote", "Yard"))]
    dev = Device()
    dev.over["/api/sensors"] = (200, {"sensors": yard})
    dev.rules = []
    pg, dev = opened("alerts", dev)
    rows = lambda: pg.eval_on_selector_all(".rule-cond", """l => l.map(r => ['sensor','metric','op','value','window']
      .map(k => r.querySelector('.rc-' + k)).filter(e => e.offsetParent).map(e => e.value))""")
    last = lambda: json.loads(dev.posts("/api/alerts")[-1][2])["rules"]
    pg.click('[data-click="alNewRule"] >> visible=true')
    pg.wait_for_timeout(400)
    check(rows() == [["", "", ">", ""]] and not pg.locator(".rc-del").first.is_visible(), "a new rule has one plain condition (%s)" % rows())
    pg.click('[data-ready="0"]')
    check(rows() == [["yard", "pressure", "drop", "3.6", "10800"], ["yard", "humidity", ">", "70"]],
          "Storm coming: pressure falling and damp air, from the sensor outside (%s)" % rows())
    pg.mouse.click(5, 400)
    check(pg.locator("#rule-modal").count() == 1, "a click beside it does not throw a ready-made rule away")
    pg.click('[data-ready="3"]')
    check(rows() == [["hall", "humidity", ">", "60"], ["yard", "dew_point", "<", "10"]] and pg.input_value("#rule-duration") == "1800",
          "Damp indoors: the room's humidity and the dew point outside (%s)" % rows())
    pg.click('[data-ready="4"]')
    check(rows() == [["", "", ">", "50"]] or rows()[0][0] == "", "a reading no sensor has leaves its sensor to be picked (%s)" % rows())
    pg.click('[data-ready="1"]')
    check(len(rows()) == 3 and not pg.locator("#rule-add").is_visible(), "Storm is here has three, and three is the most")
    check(pg.input_value("#rule-name") == "Storm is here", "a ready-made rule brings its name")
    check(pg.is_checked("#rule-act-kindle"), "and is set to show on the Kindle")
    pg.click('[data-ready="7"]')
    check(rows() == [["yard", "quiet", "30"]], "Node is silent: the node, with no metric to pick (%s)" % rows())
    pg.locator(".rc-value").fill("0")
    pg.click("#rule-save")
    pg.wait_for_timeout(200)
    check(not dev.posts("/api/alerts") and pg.locator("#rule-modal").is_visible(), "no minutes at all are refused")
    pg.locator(".rc-value").fill("30")
    pg.click("#rule-save")
    pg.wait_for_timeout(500)
    r = last()[0]
    check(r["expr"] == {"sensor": "yard", "metric": "", "op": "quiet", "value": 30, "duration_s": 0}, "and is sent so (%s)" % r)
    check(pg.locator(".ar-expr").inner_text() == "yard · no data for 30 min", "and reads as a sentence (%r)" % pg.locator(".ar-expr").inner_text())
    pg.click('[data-click="alEditRule"]')
    pg.wait_for_timeout(400)
    check(rows() == [["yard", "quiet", "30"]], "the pencil shows it (%s)" % rows())
    pg.click("#rule-cancel")
    dev.rules = []
    pg.close()
    pg, dev = opened("alerts", dev)
    pg.click('[data-click="alNewRule"] >> visible=true')
    pg.wait_for_timeout(400)
    pg.click('[data-ready="1"]')
    pg.locator(".rc-value").nth(2).fill("-3")
    n = len(dev.posts("/api/alerts"))
    pg.click("#rule-save")
    pg.wait_for_timeout(200)
    check(len(dev.posts("/api/alerts")) == n and pg.locator("#rule-modal").is_visible(), "a fall below zero is refused")
    pg.locator(".rc-value").nth(2).fill("3")
    pg.set_viewport_size({"width": 375, "height": 800})
    pg.click("#rule-save")
    pg.wait_for_timeout(500)
    r = last()[0]
    check(r["expr"] == {"sensor": "yard", "metric": "pressure", "op": "drop", "value": 1.6, "window_s": 10800, "duration_s": 0}
          and [(c["metric"], c["op"], c["value"], c["window_s"]) for c in r["and"]]
              == [("humidity", "rise", 10, 3600), ("temperature", "drop", 3, 3600)], "and is sent as three conditions (%s)" % r)
    text = pg.locator(".ar-expr").inner_text()
    check("falls by 1.6 hPa in 3 h" in text and "rises by 10 % in 1 h" in text and text.count("yard") == 1, "the rule reads as a sentence (%r)" % text)
    check(pg.eval_on_selector("#al-rules", "e => { const c = e.closest('.card'); return e.getBoundingClientRect().bottom <= c.getBoundingClientRect().bottom + 1; }"),
          "the card is as tall as the rules in it")
    pg.set_viewport_size({"width": 1280, "height": 900})
    # An untouched change of another rule, or of this one's name, keeps the rest.
    pg.click('.alert-rule .switch')
    pg.wait_for_timeout(400)
    check(last()[0]["and"] == r["and"], "switching a rule off keeps its conditions")
    pg.click('[data-click="alEditRule"]')
    pg.wait_for_timeout(400)
    check(len(rows()) == 3 and rows()[1] == ["yard", "humidity", "rise", "10", "3600"]
          and not pg.locator("#rule-ready").count(), "the pencil shows all of them (%s)" % rows())
    pg.locator(".rc-del").nth(0).click()
    pg.locator(".rc-del").nth(0).click()
    check(len(rows()) == 1 and pg.locator("#rule-add").is_visible(), "conditions can be taken away, down to one")
    pg.click("#rule-add")
    check(rows()[1][0] == "yard" and rows()[1][1] == "temperature", "a new condition starts at the same sensor")
    pg.locator(".rc-del").nth(1).click()
    pg.click("#rule-save")
    pg.wait_for_timeout(400)
    check(last()[0]["expr"]["metric"] == "temperature" and not last()[0].get("and"), "and the rule is saved with what is left")
    pg.close()

    dev = Device()
    dev.rules = [dict(RULE, id="s", name="Storm", expr={"sensor": "yard", "metric": "pressure", "op": "drop", "value": 3.6, "window_s": 10800, "duration_s": 0},
                      **{"and": [{"sensor": "yard", "metric": "humidity", "op": ">", "value": 70}]})]
    dev.toasts = [{"rule_id": "s", "name": "Storm", "value": 4.2, "values": [4.2, 82], "ts": NOW}]
    pg, dev = opened("sensors", dev, init="var si=setInterval;window.setInterval=function(f,t){return si(f,t===30000?500:t)}")
    pg.wait_for_timeout(1500)
    t = pg.locator("#toastContainer").inner_text()
    check("−4.2 hPa in 3 h" in t and "82" in t, "the notice says what each condition measured (%r)" % t)
    pg.close()

    # Marking text in a field and letting go beside the dialog is not a click
    # on the backdrop.
    def drag(pg, a, b):
        pg.mouse.move(*a); pg.mouse.down(); pg.mouse.move(*b, steps=5); pg.mouse.up()
        pg.wait_for_timeout(200)
    def middle(pg, sel):
        r = pg.locator(sel).bounding_box()
        return r["x"] + r["width"] / 2, r["y"] + r["height"] / 2
    for name, go, box, field in (
            ("rule editor", "document.querySelector('.alert-rule[data-id=r1] [data-click=alEditRule]').click()", "#rule-modal", "#rule-name"),
            ("add sensor", "openSensorWizard()", "#sensorWizard", "#wiz-id")):
        pg, dev = opened("alerts" if name == "rule editor" else "sensors", Device())
        def shown():
            return pg.locator(box).count() > 0 and pg.locator(box).is_visible()
        def start():
            pg.evaluate(go)
            pg.wait_for_timeout(400)
            if name == "add sensor":
                pg.click("#wizNext")
                pg.wait_for_timeout(200)
        start()
        at = middle(pg, field)
        drag(pg, at, (5, at[1]))
        check(shown(), name + ": marking text and letting go outside keeps it open")
        drag(pg, (5, at[1]), at)
        check(shown(), name + ": nor does a press outside that ends inside")
        pg.mouse.click(5, at[1])
        pg.wait_for_timeout(200)
        check(not shown(), name + ": a click beside an untouched one closes it")
        start()
        pg.fill(field, "Mine")
        pg.mouse.click(5, at[1])
        pg.wait_for_timeout(200)
        check(shown() and pg.input_value(field) == "Mine", name + ": but not once something is filled in")
        pg.keyboard.press("Escape")
        pg.wait_for_timeout(200)
        check(not shown(), name + ": Escape still closes it")
        pg.close()

    check(not errors, "no page errors (%s)" % errors[:3])
    browser.close()

print("\n%d failure(s)" % len(fails))
sys.exit(1 if fails else 0)
