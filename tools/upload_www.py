#!/usr/bin/env python3
"""
upload_www.py — build the web UI and upload it to a Collector over WiFi.

    python3 tools/upload_www.py <device ip>

Steps 1 and 8 of the deploy tool (tools/deploy_core.py), without its menu.
This used to be a second uploader: it deleted /www before it knew that the new
files would fit, ignored every refused request and ended with "All done!"
whatever had happened. One implementation is enough. The exit code is not 0
when a file did not get through.
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import deploy_core as dc   # noqa: E402


def main(argv: list[str]) -> int:
    if len(argv) != 2 or argv[1].startswith("-"):
        print(__doc__.strip())
        return 0 if argv[1:] in (["-h"], ["--help"]) else 2
    cfg = dc.load_cfg()
    cfg["device_ip"] = argv[1].removeprefix("http://").rstrip("/")
    cfg["wipe_before_upload"] = False
    m = dc.DeployManager(cfg)
    m.on_step_output = lambda text: print(text, end="", flush=True)
    return 0 if m.run_steps([1, 8]) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
