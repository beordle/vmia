"""Summarize complete synchronous Mach exchanges from a VMIA JSON timeline."""
import argparse
from collections import defaultdict
import json
from statistics import median
import sys


def exchanges(events, code, client=None):
    # Match one synchronous syscall on one task. Channel handles can be used
    # repeatedly and unrelated requests can be interleaved on other threads.
    sends, receives, calls = {}, {}, defaultdict(list)
    for e in events:
        kind = e["event"]
        if kind not in ("mach.send", "mach.receive", "mach.wake", "mach.locked", "sched.unblock"):
            continue
        if kind == "mach.send" and e["tx"]:
            sends[e["tx"]] = e
        if kind == "mach.receive" and e["tx"]:
            receives[e["tx"]] = e
        if e["call"]:
            calls[e["identity"], e["call"]].append(e)
    for tx, req in receives.items():
        if req["code"] != code or tx not in sends:
            continue
        start = sends[tx]
        if not start["call"] or not start["identity"]:
            continue
        if not start["parent"] or start["object"] != req["object"] or start["pid"] == req["pid"]:
            continue
        if client is not None and start["pid"] != client:
            continue
        call = calls[start["identity"], start["call"]]
        replies = [e for e in call if e["event"] == "mach.receive" and e["object"] == start["parent"]
                   and e["code"] == code + 100 and e["tx"] in sends]
        if len(replies) != 1:
            continue
        end = replies[0]
        reply = sends[end["tx"]]
        if end["pid"] != start["pid"] or reply["pid"] != req["pid"] or reply["object"] != end["object"]:
            continue
        a, b, c, d = (e["time_ns"] for e in (start, req, reply, end))
        if not a <= b <= c <= d:
            continue
        row = dict(request=b - a, service=c - b, reply=d - c, total=d - a)
        # Only attribute the direct wake when there is exactly one matching
        # wait. A relay can deliver before this thread wakes, or without it.
        resumed = [e for e in call if e["event"] == "mach.wake" and e["code"] == 1
                   and e["object"] == end["object"] and c <= e["time_ns"] <= d]
        if len(resumed) == 1:
            wake = resumed[0]
            w = wake["time_ns"]
            locks = [e["time_ns"] for e in call if e["event"] == "mach.locked" and e["code"] == 1
                     and e["wait"] == wake["wait"] and e["object"] == end["object"] and w <= e["time_ns"] <= d]
            if len(locks) == 1:
                row.update(to_wake=w - c, relock=locks[0] - w, post_lock=d - locks[0])
                unblock = [e["time_ns"] for e in call if e["event"] == "sched.unblock"
                           and e["wait"] == wake["wait"] and w <= e["time_ns"] <= locks[0]]
                if len(unblock) == 2:
                    row.update(abi=locks[0] - max(unblock))
        yield row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--id", type=int, default=17020, help="MIG request ID, reply ID must be request + 100")
    parser.add_argument("--pid", type=int, help="client PID in the recording")
    args = parser.parse_args()
    recording = json.load(sys.stdin)
    rows = list(exchanges(recording["events"], args.id, args.pid))
    meta = recording["metadata"]
    print(" ".join(f"{k}={meta[k]}" for k in ("session", "overwritten", "lost", "gaps")))
    if not rows:
        sys.exit("No complete exchanges in this window")
    print("stage n median_us p95_us")
    for stage in ("request", "service", "reply", "total", "to_wake", "relock", "abi", "post_lock"):
        values = sorted(r[stage] for r in rows if stage in r)
        if values:
            print(stage, len(values), f"{median(values)/1000:.2f}", f"{values[(95*len(values)-1)//100]/1000:.2f}")


if __name__ == "__main__":
    main()
