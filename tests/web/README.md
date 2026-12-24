# Browser tests

The web pages are the one part of this project with no other way to be checked.
They are not compiled, so nothing else here would notice a page that fetches a
field the firmware does not send, references an icon that is not in the sheet,
or wires a button to a handler `core.js` never registered in its allowlist.
Every one of those opens a window that looks fine and does nothing.

So: serve `www/` with the device's API stubbed, open it in a real browser, and
assert on what is painted.

```
python3 tests/web/mock_device.py 8765 &
python3 tests/web/drive_nodes_page.py
python3 tests/web/drive_kindle_page.py
python3 tests/web/drive_sensors_page.py
python3 tests/web/drive_sensor_chart.py
python3 tests/web/drive_overview_sparks.py
python3 tests/web/drive_modules_page.py
python3 tests/web/drive_web_guards.py
python3 tests/web/drive_ui_layout.py
```

| | |
|---|---|
| [`mock_device.py`](mock_device.py) | serves `www/` and stubs the endpoints these pages use |
| [`drive_nodes_page.py`](drive_nodes_page.py) | drives `#settings_nodes` (ESP-NOW + WiFi remote, merged, with node firmware updates) in Chromium |
| [`drive_kindle_page.py`](drive_kindle_page.py) | drives `#settings_kindle` in Chromium |
| [`drive_sensors_page.py`](drive_sensors_page.py) | drives the Sensors page's remote-sensor editor in Chromium |
| [`drive_sensor_chart.py`](drive_sensor_chart.py) | the Sensors page's cards after Refresh, and the Sensor chart reading the data log's history |
| [`drive_overview_sparks.py`](drive_overview_sparks.py) | the Overview's sparklines drawn from one `/api/sparks` request, with no `/api/data` request, and a series the device leaves out drawn as nothing |
| [`drive_modules_page.py`](drive_modules_page.py) | drives `#settings_modules`, including what it says when the reply will not parse |
| [`drive_web_guards.py`](drive_web_guards.py) | what the pages do when a read fails (no Save over a config that was never read), where a delete goes, unsaved node edits, the restart wait, and the alert rules: edit, delete, snooze, browser notices |
| [`drive_ui_layout.py`](drive_ui_layout.py) | nothing cut off on a phone, the sensor wizard from the keyboard, rule names and units in the alert history, what "Auto" picked, and the first-run page's language and theme |
| [`mock_node.py`](mock_node.py) | a sensor node's setup API (docs/NODE_CONFIG.md §6, and the firmware upload of docs/NODE_OTA.md §5), WiFi or ESP-NOW, serving the committed `src/nodecfg/NodePortalPage.h` |
| [`drive_node_portal.py`](drive_node_portal.py) | walks the node's own setup wizard for both transports at 360 px |

The node page is not part of `www/`, so it has its own mock:

```
python3 tests/web/mock_node.py 8790 &          # ?transport=wifi|espnow on / resets it
MOCK_PORT=8790 python3 tests/web/drive_node_portal.py
```

`drive_modules_page.py` binds a second port, `MOCK_PORT + 100`, for a proxy it
puts in front of the mock. That is how it corrupts the one response under test
— a body cut short mid-document, which is what an ESPAsyncWebServer stream
that runs out of heap produces — without teaching the shared mock to lie.

`drive_nodes_page.py` replaces the former `drive_espnow_page.py`: redesign 1a
merged the Battery nodes (ESP-NOW) and Remote WiFi nodes pages into one list,
transport shown as a column, with `#settings_espnow`/`#settings_remote`
retired and no redirect — so there is nothing left at the old URL to drive.

Needs `pip install playwright` and a browser. `CHROMIUM_PATH` points the driver
at an existing Chromium when one is already installed; without it Playwright
uses its own (`playwright install chromium`). `MOCK_PORT` and `SCREENSHOT` are
the other two knobs.

## What it actually checks

Rendering, and then behaviour: clicking the pairing button and watching the
badge flip, renaming a node and watching the change round-trip through the API
and re-render, forgetting one and watching it leave the list.

On the Nodes page the assertions that matter most are the two **nulls**,
carried over unchanged from the ESP-NOW-only page this replaced.
`/api/espnow/status` sends `null` for an unavailable RSSI — Arduino core 2.x
hands the receive callback no signal information at all — and for a remaining
life the battery model refuses to estimate. Both have to read as a dash. A zero
in either would be a number somebody believes. (Redesign 1a moved the
remaining-life estimate from an always-visible badge to the battery badge's
`title` — a six-column table has no room for a seventh column just for it —
so the driver checks the attribute instead of painted text, but the same
null-is-not-zero rule applies.)

On the e-ink settings page it is the **bitmasks**. Weight and visibility travel
as two integers whose bits are defined in `src/core/Config.h` and repeated in
`www/js/kindle.js`, and a page that reads a mask back correctly while writing
the neighbouring bit looks perfect and silently toggles the wrong setting. So
the driver sets bits in both directions, reads the mask back off the wire, and
compares it against the exact value the firmware's constants say it should be.
The mock also starts from a non-default configuration on purpose: a page that
renders correctly only when every value is zero has never had its select boxes
proven against anything.

## A note on the first run of this file

It reported seven failures against a page that was rendering perfectly. Five
were case: `.badge` carries `text-transform: uppercase`, so `inner_text()`
returns what is **painted** rather than what the DOM holds, and the assertions
compared against the DOM's casing. Two were 404s from routes the mock does not
serve — a plain download link in the settings hub — counted as page errors.

Both are fixed, and the episode is written down because it is the failure mode
a browser test has that a unit test does not: it can be wrong about the thing it
is looking at while the thing itself is fine, and a wall of red is exactly as
misleading as a wall of green.
