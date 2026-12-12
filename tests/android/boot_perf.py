"""Summarize existing cold_boot.py evidence, without polling a running guest."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
from statistics import median

from cold_boot import process_start_timeouts, read


MILESTONE = re.compile(r"\b(boot_progress_\w+|sf_stop_bootanim|wm_boot_animation_done)\s*:\s*(\d+)\s*$")
PROCESS = re.compile(r"\bam_proc_(start|bound)\s*:\s*\[(\d+),(\d+),([^\]]+)\]")


def boot_timing(guest):
    """Guest uptime for milestones, paired logcat wall times for application binding."""
    milestones, pending, bound = {}, {}, []
    unmatched = 0
    for line in guest.splitlines():
        event = MILESTONE.search(line)
        if event:
            milestones[event[1]] = int(event[2])
            continue
        event = PROCESS.search(line)
        if not event:
            continue
        fields = event[4].split(",")
        start = event[1] == "start"
        if start and len(fields) < 2:
            continue
        process = fields[1 if start else 0]
        key = (int(event[2]), int(event[3]), process)
        try:
            # logcat threadtime omits the year. Use a leap year for February 29.
            ts = datetime.strptime("2000-" + line[:18], "%Y-%m-%d %H:%M:%S.%f")
        except ValueError:
            continue
        if start:
            unmatched += key in pending
            pending[key] = ts
            continue
        began = pending.pop(key, None)
        if began is None:
            continue
        if began.month == 12 and ts.month == 1:
            ts = ts.replace(year=2001)
        if ts < began:
            unmatched += 1
            continue
        bound.append(dict(pid=key[1], process=process, ms=round((ts - began).total_seconds() * 1000)))
    bound.sort(key=lambda row: row["ms"])
    return dict(milestones_ms=milestones, matched=len(bound), unmatched_starts=unmatched + len(pending),
                median_ms=median(row["ms"] for row in bound) if bound else None,
                p95_ms=bound[(95 * len(bound) - 1) // 100]["ms"] if bound else None,
                slowest=bound[-1] if bound else None, timeouts=process_start_timeouts(guest))


def summarize(directory):
    report = json.loads((directory / "results.json").read_text())
    for run in report["runs"]:
        guest = read(directory / run["attempt"] / "guest.log")
        yield dict(attempt=run["attempt"], passed=run["passed"], first_seen_s=run.get("first_seen_s"),
                   timing=boot_timing(guest) if guest else None)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    print(json.dumps(list(summarize(parser.parse_args().report)), indent=2))
