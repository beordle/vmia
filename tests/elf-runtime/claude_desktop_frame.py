"""Validate a fresh offline Claude Desktop run without shipping the application."""

import json
from pathlib import Path
import sys


def check(run):
    diagnostics = (run / "log").read_bytes()
    if not diagnostics:
        raise ValueError("empty worker log")
    if b"VMIA DARWIN CRASH" in diagnostics or b"translated ARM64 stopped" in diagnostics:
        raise ValueError("worker reported a crash, including a possible helper failure")
    main = (run / "upper/root/Library/Logs/Claude/main.log").read_text(errors="replace")
    # A window created visible need not emit a separate show event.
    visible = "main window shown" in main or any(
        "main window created" in line and "visible: true" in line for line in main.splitlines())
    if not visible or "ERR_INTERNET_DISCONNECTED" not in main:
        raise ValueError("missing main window or offline load failure")
    # Electron can show a fully opaque window but never present any page content.
    for line in reversed(main.splitlines()):
        if "shell page" in line and "timeline" in line and "painted_ms" in line:
            timing = json.loads(line[line.index("{"):])
            paint, present = timing.get("painted_ms"), timing.get("presented_ms")
            if not all(type(t) in (int, float) and t >= 0 for t in (paint, present)) or present < paint:
                raise ValueError(f"unconfirmed frame: painted_ms={paint}, presented_ms={present}")
            print(f"Claude Desktop offline frame: painted_ms={paint}, presented_ms={present}")
            return
    raise ValueError("no shell timeline yet (normally emitted after one minute)")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} RUN_DIRECTORY")
    try:
        check(Path(sys.argv[1]))
    except (OSError, ValueError) as exc:
        raise SystemExit(str(exc)) from None
