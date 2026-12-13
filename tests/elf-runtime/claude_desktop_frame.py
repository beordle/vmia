"""Validate fresh offline Claude Desktop runs without shipping the application."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import re


def check_reload(lines):
    # Log stamps are whole seconds. Leave a second on either side of the
    # interval to exclude the current burst and the scheduled automatic retry.
    previous = started = None
    for line in lines:
        failure = re.search(r"Main view load failure #\d+.*retrying in (\d+)s", line)
        if failure:
            previous = (datetime.fromisoformat(line[:19]), int(failure[1]))
            started = None
        elif previous and "Loading claude.ai in place of the current URL" in line:
            elapsed = (datetime.fromisoformat(line[:19]) - previous[0]).total_seconds()
            started = elapsed if 1 < elapsed < previous[1] - 1 else None
        elif started and "Failed to load URL: https://claude.ai/" in line:
            if "ERR_INTERNET_DISCONNECTED" not in line:
                started = None
                continue
            print(f"Offline reload after {started:g}s, scheduled retry after {previous[1]}s")
            return
    raise ValueError("no completed offline reload ahead of the scheduled retry")


def check_shell_fallback(main):
    # Require the consumer to acknowledge the result, even if the window painted.
    init = "[CCD] Initialized with version "
    if init not in main:
        raise ValueError("missing CCD initialization record")
    if main.count(init) != 1:
        raise ValueError("expected one fresh launch per run directory")
    if "Shell environment extraction timed out" in main:
        raise ValueError("Claude timed out extracting the shell environment")
    if "Shell environment extraction failed" in main or "desktop_ccd_shell_env_extraction_failed" in main:
        raise ValueError("Claude reported a shell environment extraction failure")
    if "env -0 failed" in main:
        raise ValueError("CCD fell back to newline-separated environment entries")
    success = re.search(r"\[CCD\] Resolved ([1-9][0-9]*) login-shell env vars", main.partition(init)[2])
    if not success:
        raise ValueError("no positive CCD login-shell environment result")
    print(f"CCD resolved {success[1]} login-shell variables")


def check_worker(diagnostics):
    if not diagnostics:
        raise ValueError("empty worker log")
    marker = b"VMIA DARWIN CRASH"
    if marker not in diagnostics:
        if b"translated ARM64 stopped" in diagnostics:
            raise ValueError("worker reported a crash: translated ARM64 stopped")
        return

    # Only the first report's own ring belongs to the faulting thread. INSPECT
    # repeats rings for other threads, including unrelated errors.
    report = diagnostics.partition(marker)[2].partition(b"\n===")[0].decode(errors="replace")
    details = []
    header = report.split("\n", 1)[0]
    if "comm=Claude Helper (Renderer)" in header:
        details.append("Renderer")
    elif "comm=Claude Helper " in header:
        details.append("Helper")
    last = re.search(r"^ +RING\[-1\] (\w+\(-?\d+\))[^\n]*? = (-?\d+)[^\n]*(?:\n|$)", report, re.M)
    if last:
        result = " returned " + last[2] if last[2].startswith("-") else ""
        details.append("last syscall " + last[1] + result)
        lines = report[last.end():].splitlines()
        if lines and re.fullmatch(r" +KEVENT_FAULT stage=[a-z-]+", lines[0]):
            details.append(lines[0].strip())
        elif lines and re.fullmatch(r" +KEVENT_ERROR filter=-?\d+ flags=\w+ fflags=\w+ errno=\d+", lines[0]):
            details.append(lines[0].strip())
            if len(lines) > 1 and re.fullmatch(
                    r" +WORKLOOP_GUARD readable=[0-7]/8 cause=(unmapped|no-read-permission)", lines[1]):
                details.append(lines[1].strip())
    raise ValueError("worker reported a crash" + (": " + ", ".join(details) if details else ""))


def check_ca_worker(main):
    # A main-thread fallback also emits "prewarm finished".
    fork = "[system-certificates] worker forked"
    if main.count(fork) != 1:
        raise ValueError("expected one system certificate worker launch")
    if "[system-certificates] worker exited" in main or "[systemCAs] no worker answered" in main:
        raise ValueError("system certificate worker exited or fell back to the main thread")
    after = main.partition(fork)[2]
    done = re.search(r"System CA prewarm finished in (\d+)ms", after)
    if not done:
        raise ValueError("missing system CA prewarm after worker launch")
    if "open EIO" in after[:done.start()]:
        raise ValueError("open EIO during system certificate worker startup")
    print(f"System CA prewarm completed in {done[1]}ms without a logged fallback")


def check_task_policy(diagnostics, main):
    # Electron can forward a utility worker's stderr to main.log.
    for policy in ("TASK_CATEGORY_POLICY", "TASK_SUPPRESSION_POLICY"):
        marker = "task_policy_set " + policy + ":"
        if marker.encode() in diagnostics or marker in main:
            raise ValueError(f"task_policy_set failed for {policy}")


def check(run, reload=False, reject_shell_fallback=False, require_ca_worker=False, reject_policy_errors=False):
    diagnostics = (run / "log").read_bytes()
    check_worker(diagnostics)
    main = (run / "upper/root/Library/Logs/Claude/main.log").read_text(errors="replace")
    if reject_policy_errors:
        check_task_policy(diagnostics, main)
    lines = main.splitlines()
    # A window created visible need not emit a separate show event.
    visible = "main window shown" in main or any(
        "main window created" in line and "visible: true" in line for line in lines)
    if not visible or "ERR_INTERNET_DISCONNECTED" not in main:
        raise ValueError("missing main window or offline load failure")
    # Electron can show a fully opaque window but never present any page content.
    for line in reversed(lines):
        if "shell page" in line and "timeline" in line and "painted_ms" in line:
            timing = json.loads(line[line.index("{"):])
            paint, present = timing.get("painted_ms"), timing.get("presented_ms")
            if not all(type(t) in (int, float) and t >= 0 for t in (paint, present)) or present < paint:
                raise ValueError(f"unconfirmed frame: painted_ms={paint}, presented_ms={present}")
            print(f"Claude Desktop offline frame: painted_ms={paint}, presented_ms={present}")
            if reload:
                check_reload(lines)
            if reject_shell_fallback:
                check_shell_fallback(main)
            if require_ca_worker:
                check_ca_worker(main)
            return
    raise ValueError("no shell timeline yet (normally emitted after one minute)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, nargs="+", help="one fresh directory per launch")
    parser.add_argument("--reload", action="store_true", help="also require an early offline retry after clicking Reload")
    parser.add_argument("--reject-shell-fallback", action="store_true",
                        help="require CCD to resolve login-shell variables without a logged extraction failure")
    parser.add_argument("--require-ca-worker", action="store_true",
                        help="require system CA prewarm without worker exit or main-thread fallback")
    parser.add_argument("--reject-policy-errors", action="store_true",
                        help="reject task category or suppression errors in worker or application logs")
    args = parser.parse_args()
    if len({run.resolve() for run in args.run}) != len(args.run):
        parser.error("each launch requires a distinct run directory")
    failures = 0
    for run in args.run:
        if len(args.run) > 1:
            print(run.name, flush=True)
        try:
            check(run, args.reload, args.reject_shell_fallback, args.require_ca_worker, args.reject_policy_errors)
        except (OSError, ValueError) as exc:
            if len(args.run) == 1:
                raise SystemExit(str(exc)) from None
            print(f"FAILED {exc}")
            failures += 1
    if len(args.run) > 1:
        print(f"{len(args.run) - failures}/{len(args.run)} launches passed")
    if failures:
        raise SystemExit(1)
