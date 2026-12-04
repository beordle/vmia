#!/usr/bin/env python3
"""Summarize a VMIA perf recording over a resize or host uptime interval."""

import argparse
import collections
import json


def resize_intervals(events):
    groups = collections.defaultdict(dict)
    for event in events:
        if event["event"] == "resize":
            groups[event["window"], event["serial"]].setdefault(event["stage"], event)
    return {key: stages for key, stages in groups.items()
            if "configure" in stages and not stages["configure"]["detail"] and "layer_submit" in stages}


def seconds_between(left, right):
    return max(0, right - left) / 1_000_000_000


def print_resize_host(stages, events, threads):
    configure = stages["configure"]
    start, sent = configure["started_ns"], configure["time_ns"]
    host = {}
    for row in events:
        if row["stage"] not in ("host_enqueue", "host_dequeue") or row["window"] != configure["window"]:
            continue
        # Each record converts its timestamps from monotonic to raw uptime.
        if abs(row["started_ns"] - start) <= 100_000:
            host[row["stage"]] = row
    enqueue, dequeue = host.get("host_enqueue"), host.get("host_dequeue")
    if enqueue is not None and dequeue is not None:
        before = seconds_between(start, enqueue["time_ns"]) * 1000
        queued = seconds_between(enqueue["time_ns"], dequeue["time_ns"]) * 1000
        dispatch = seconds_between(dequeue["time_ns"], sent) * 1000
        print(f"  Host enqueue {before:.2f} ms, queue {queued:.2f} ms, dispatch {dispatch:.2f} ms "
              f"(queue depth {enqueue['detail']}, Wayland thread {dequeue['host_tid']})")
        states = threads.get((dequeue["pid"], dequeue["host_tid"]), ())
        sampled = collections.Counter()
        for left, right in zip(states, states[1:]):
            overlap = min(sent, right["time_ns"]) - max(start, left["time_ns"])
            if overlap > 0 and right["time_ns"] - left["time_ns"] <= 50_000_000:
                sampled[left["state"]] += overlap
        if sampled:
            print("  Wayland thread samples (running or runnable / waiting / uninterruptible) "
                  f"{sampled[1] / 1e6:.2f} / {sampled[3] / 1e6:.2f} / {sampled[4] / 1e6:.2f} ms")
    flush = stages.get("host_flush")
    if flush is not None:
        elapsed = seconds_between(sent, flush["time_ns"]) * 1000
        print(f"  Socket flush {elapsed:.2f} ms, {flush['detail']} bytes still queued")
    for row in events:
        if row["stage"] == "wayland_request" and row["started_ns"] < sent and row["time_ns"] > start:
            overlap = seconds_between(max(start, row["started_ns"]), min(sent, row["time_ns"])) * 1000
            print(f"  Overlapping Wayland request kind {row['detail'] >> 16} opcode {row['detail'] & 0xffff}, "
                  f"{overlap:.2f} ms")
    submit = stages["layer_submit"]
    commit, displayed = submit["started_ns"], submit["time_ns"]
    ack = stages.get("ack")
    if ack is not None and commit >= ack["time_ns"]:
        acknowledged = ack["time_ns"]
        commits = [row for row in events
                   if row["stage"] == "commit" and row["window"] == configure["window"]
                   and row["serial"] == configure["serial"] and acknowledged <= row["time_ns"] <= commit + 100_000]
        elapsed = seconds_between(acknowledged, commit) * 1000
        line = f"  ACK to displayed frame's buffer commit {elapsed:.2f} ms"
        if commits:
            first = seconds_between(acknowledged, commits[0]["time_ns"]) * 1000
            line += f", first recorded commit {first:.2f} ms ({len(commits)} commits)"
            incomplete = sum(bool(row["detail"]) for row in commits)
            if incomplete:
                line += f", {incomplete} with incomplete geometry"
        print(line)
    copies = (row for row in events
              if row["stage"] == "copy" and row["window"] == configure["window"]
              and row["serial"] == configure["serial"]
              and row["started_ns"] >= commit - 100_000 and row["time_ns"] <= displayed)
    copy = max(copies, default=None, key=lambda row: row["time_ns"])
    if commit and copy is not None:
        pending = seconds_between(commit, copy["started_ns"]) * 1000
        preparing = seconds_between(copy["started_ns"], copy["time_ns"]) * 1000
        presentation = seconds_between(copy["time_ns"], displayed) * 1000
        print(f"  Frame wait {pending:.2f} ms, preparation {preparing:.2f} ms, "
              f"prepared to layer {presentation:.2f} ms (copy thread {copy['host_tid']})")
    dropped = sum(row["stage"] == "frame_drop" and row["window"] == configure["window"]
                  and start <= row["time_ns"] <= displayed for row in events)
    if dropped:
        print(f"  Dropped frames after mouse-up {dropped}")


def clipped_fraction(left, right, start, end):
    span = right - left
    return max(0, min(right, end) - max(left, start)) / span if span > 0 else 0


def counter_deltas(rows, start, end, fields, include_initial=True):
    deltas = dict.fromkeys(fields, 0.0)
    previous = None
    for row in rows:
        if previous is None:
            if include_initial and start <= row["time_ns"] <= end:
                for field in fields:
                    deltas[field] += row[field]
        else:
            fraction = clipped_fraction(previous["time_ns"], row["time_ns"], start, end)
            for field in fields:
                deltas[field] += (row[field] - previous[field]) * fraction
        previous = row
    return deltas


def print_summary(events, start, end, selected_tid):
    metrics = collections.defaultdict(list)
    threads = collections.defaultdict(list)
    processes = collections.defaultdict(list)
    discrete = collections.Counter()
    samples = collections.Counter()
    cpu = 0.0
    for event in events:
        name = event["event"]
        if name == "counters":
            metrics[event["pid"], event["host_tid"], event["metric"]].append(event)
        elif name == "thread_state":
            threads[event["pid"], event["host_tid"]].append(event)
        elif name == "process_vm":
            processes[event["pid"]].append(event)
        elif "elapsed_ns" in event:
            left, span = event["time_ns"], event["elapsed_ns"]
            discrete[name] += span * clipped_fraction(left, left + span, start, end)
    for states in threads.values():
        for left, right in zip(states, states[1:]):
            fraction = clipped_fraction(left["time_ns"], right["time_ns"], start, end)
            if not fraction:
                continue
            elapsed = right["time_ns"] - left["time_ns"]
            if elapsed > 50_000_000:
                continue
            samples[left["state"]] += elapsed * fraction
            cpu += sum((right[field] - left[field]) * fraction for field in ("user_ns", "system_ns"))
    total = collections.defaultdict(collections.Counter)
    for (_, _, metric), rows in metrics.items():
        total[metric].update(counter_deltas(rows, start, end, ("count", "wall_ns", "cpu_ns", "cpu_samples")))

    print(f"Interval {start}..{end} ns ({seconds_between(start, end) * 1000:.2f} ms)")
    print(f"Host thread CPU {cpu / 1e6:.3f} ms in sampled intervals")
    print("Sampled host states (running or runnable / waiting / uninterruptible) "
          f"{samples[1] / 1e6:.2f} / {samples[3] / 1e6:.2f} / {samples[4] / 1e6:.2f} ms")
    print("Metric                 calls    wall ms     CPU ms   CPU samples")
    for metric, stats in sorted(total.items()):
        if not stats["count"]:
            continue
        if metric in ("direct_branch", "indirect_branch"):
            estimate = stats["cpu_ns"] * stats["count"] / stats["cpu_samples"] if stats["cpu_samples"] else None
            if estimate is None or estimate > stats["wall_ns"]:
                cpu_text = f"≤{stats['wall_ns'] / 1e6:.3f}"
            else:
                cpu_text = f"~{estimate / 1e6:.3f}"
        elif metric in ("translate_page", "reuse_page"):
            cpu_text = f"{stats['cpu_ns'] / 1e6:.3f}"
        else:
            cpu_text = "—"
        print(f"{metric:20s} {stats['count']:7.0f} {stats['wall_ns'] / 1e6:10.3f} {cpu_text:>10s}"
              f" {stats['cpu_samples']:12.0f}")
    print("Recorded spans ≥ threshold (may overlap, ms) "
          + ", ".join(f"{name} {elapsed / 1e6:.3f}" for name, elapsed in sorted(discrete.items())))
    if selected_tid is None:
        for pid, rows in sorted(processes.items()):
            if len(rows) < 2:
                continue
            deltas = counter_deltas(rows, start, end, ("faults", "pageins", "cow_faults", "context_switches"),
                                    include_initial=False)
            print(f"PID {pid} process-wide counter deltas "
                  + ", ".join(f"{name} {count:.0f}" for name, count in deltas.items()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("--pid", type=int, help="host process ID")
    parser.add_argument("--tid", type=int, help="guest thread ID")
    interval = parser.add_mutually_exclusive_group()
    interval.add_argument("--serial", type=int, help="analyze one final Wayland resize")
    interval.add_argument("--interval", type=int, nargs=2, metavar=("START_NS", "END_NS"),
                          help="analyze a range of host uptime nanoseconds")
    parser.add_argument("--phase", choices=("release-to-submit", "ack-to-buffer"), default="release-to-submit",
                        help="scope thread and syscall metrics to a phase of --serial")
    args = parser.parse_args()
    if args.phase != "release-to-submit" and args.serial is None:
        parser.error("--phase requires --serial")
    scoped, resize_events = [], []
    first, last, dropped = None, None, 0
    with open(args.trace, encoding="utf-8") as trace:
        for line in trace:
            if not line.strip():
                continue
            event = json.loads(line)
            stamp = event["time_ns"]
            first = stamp if first is None else min(first, stamp)
            last = stamp if last is None else max(last, stamp)
            if event["event"] == "resize":
                resize_events.append(event)
            elif event["event"] == "lost":
                dropped += event["count"]
            elif (args.pid is None or event["pid"] == args.pid) and (args.tid is None or event["guest_tid"] == args.tid):
                scoped.append(event)
    if first is None:
        parser.error("the trace has no events")
    scoped.sort(key=lambda row: row["time_ns"])
    resize_events.sort(key=lambda row: row["time_ns"])
    host_threads = collections.defaultdict(list)
    for event in scoped:
        if event["event"] == "thread_state" and not event["guest_tid"]:
            host_threads[event["pid"], event["host_tid"]].append(event)
    resizes = resize_intervals(resize_events)
    start, end = args.interval or (first, last)
    if args.serial is not None:
        selected = [stages for (_, serial), stages in resizes.items() if serial == args.serial]
        if len(selected) != 1:
            parser.error("no unique complete final resize for that serial")
        start = selected[0]["configure"]["started_ns"]
        end = selected[0]["layer_submit"]["time_ns"]
        if args.phase == "ack-to-buffer":
            ack = selected[0].get("ack")
            end = selected[0]["layer_submit"]["started_ns"]
            if ack is None or not end:
                parser.error("selected resize has no complete ACK-to-buffer phase")
            start = ack["time_ns"]
    if start >= end:
        parser.error("interval must have a positive duration")
    for (window, serial), stages in sorted(resizes.items()):
        if args.serial is not None and serial != args.serial:
            continue
        stamp = stages["configure"]["started_ns"]
        tail = stages["layer_submit"]["time_ns"]
        if stamp > end or tail < start:
            continue
        print(f"Resize window {window} serial {serial}, release to layer submit {seconds_between(stamp, tail) * 1000:.2f} ms, "
              f"uncovered {stages['layer_submit']['detail']} pt²")
        print_resize_host(stages, resize_events, host_threads)
    print_summary(scoped, start, end, args.tid)
    if dropped:
        print(f"At least {dropped} events were dropped during recording.")


if __name__ == "__main__":
    main()
