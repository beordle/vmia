"""Repeat cold boots on Apple Silicon. No retries, one fresh instance per attempt."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import signal
import shutil
import subprocess
import time


def read(path):
    return path.read_text(errors="replace").strip() if path.is_file() else ""


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def anr_evidence(tags, guest):
    # Logcat can lose the am_anr event while retaining the subsequent kill.
    # Keep process names and DropBox counts separate to avoid double counting.
    evidence = {tag: n for tag, n in tags.items() if tag.endswith("_anr")}
    processes = set()
    for line in guest.splitlines():
        match = re.search(r"\b(am_anr|am_kill)\s*:\s*\[\d+,\d+,([^,]+),", line)
        if match and (match[1] == "am_anr" or line.rstrip().endswith(",bg anr]")):
            processes.add(match[2])
    if processes:
        evidence["processes"] = sorted(processes)
    return evidence


def process_start_timeouts(guest):
    # One incident can leave both entries. Retain the PID for trace timeline --pid.
    incidents = {}
    for line in guest.splitlines():
        match = re.search(r"\bam_process_start_timeout\s*:\s*\[\d+,(\d+),\d+,([^,\]]+)\]", line)
        if not match:
            match = re.search(r"\bam_kill\s*:\s*\[\d+,(\d+),([^,]+),-?\d+,start timeout\]", line)
        if match:
            pid, name = int(match[1]), match[2]
            incidents[pid, name] = {"pid": pid, "process": name}
    return list(incidents.values())


def guest_health(tags, guest):
    crashes = Counter({tag: count for tag, count in tags.items()
                       if tag.endswith(("_crash", "_watchdog"))})
    # Logcat may contain the only surviving evidence if DropBox was rate limited.
    for marker in ("am_crash", "FATAL EXCEPTION", "WATCHDOG KILLING SYSTEM PROCESS", "Fatal signal"):
        count = len(re.findall(r"\b" + marker + r"\b", guest))
        if count:
            crashes[marker] = count
    return dict(crashes=crashes, dead_system=guest.count("DeadSystemException"),
                anr=anr_evidence(tags, guest), process_start_timeouts=process_start_timeouts(guest))


def sample(vm, state, out, n):
    path = state / "boot.vmtrace"
    if not path.is_file():
        return
    for query, extra in (("waits", []), ("timeline", ["--kind", "resource.limit"])):
        try:
            data = subprocess.check_output([vm, "trace", query, path, *extra, "--json"],
                                           timeout=12, stderr=subprocess.DEVNULL)
            obj = json.loads(data)
        except (subprocess.SubprocessError, ValueError):
            continue  # A new instance can still be formatting the recording.
        if query == "timeline" and not obj["events"]:
            continue
        (out / f"{query}-{n:04}.json").write_bytes(data)


def attempt(args, out):
    out.mkdir(mode=0o700)
    log = out / "run.log"
    start = time.monotonic()
    cmd = ["sh", Path(__file__).with_name("run_redroid_hv.sh"), args.vm, args.root, str(args.vcpus)]
    env = dict(os.environ, VMIA_ANDROID_RECORD="waits", VMIA_ANDROID_STABLE_SECONDS=str(args.stable_seconds),
               VMIA_ANDROID_CHECK_USER="1", VMIA_ANDROID_TRACE="0", VMIA_ANDROID_SCREENSHOT="0")
    state = None
    n = 0
    with log.open("w") as stream, subprocess.Popen(cmd, env=env, stdout=stream,
                                                   stderr=subprocess.STDOUT, start_new_session=True) as child:
        try:
            while child.poll() is None:
                if state is None and read(log).startswith("/tmp/vmia-redroid-hv."):
                    state = Path(read(log).splitlines()[0])
                    print(out.name, state, flush=True)
                if time.monotonic() - start > args.timeout:
                    break
                if state:
                    sample(args.vm, state, out, n)
                    n += 1
                try:
                    child.wait(timeout=10 if state else 1)
                except subprocess.TimeoutExpired:
                    pass
        finally:
            if child.poll() is None:
                if state:
                    try:
                        subprocess.run([args.vm, "stop", "redroid"], env=dict(env, VMIA_HOME=str(state)),
                                       timeout=15, capture_output=True)
                    except subprocess.TimeoutExpired:
                        pass
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()
    result = dict(attempt=out.name, state=str(state), status=child.returncode,
                  duration_s=round(time.monotonic() - start, 1), passed=False)
    if not state:
        return result
    sample(args.vm, state, out, n)
    for name in ("boot.vmtrace", "boot.log", "boot-completed.log", "dropbox.log", "guest.log",
                 "binder-stats.log", "ps-before", "ps-after", "server-before", "server-after", "server-failure.txt",
                 "ce-available", "anr.txt", "network.log", "internet.log", "exec.err", "stop.log"):
        if (state / name).is_file():
            shutil.copyfile(state / name, out / name)
    reads = read(state / "boot-completed.log").splitlines()
    success = [int(x.split()[0]) for x in reads if x.endswith(" status=0 sys.boot_completed=1")]
    before, after = [read(state / ("server-" + t)) for t in ("before", "after")]
    tags = Counter(line.split("@")[0] for line in read(state / "dropbox.log").splitlines())
    guest = read(state / "guest.log")
    limits = {}
    for f in sorted(out.glob("timeline-*.json")):
        for event in json.loads(read(f))["events"]:
            limits[event["source"], event["seq"]] = event["resource"]
    waits = sorted(out.glob("waits-*.json"))
    health = guest_health(tags, guest)
    result.update(before=before, after=after, ce=read(state / "ce-available"), dropbox=tags,
                  successful_reads=success, queries=len(reads), limits=Counter(limits.values()),
                  samples=len(waits), **health)
    if waits:
        info = json.loads(read(waits[-1]))["metadata"]
        result["trace"] = info
        if success:
            result["first_seen_s"] = round(success[0] - info["wall_ns"] / 1e9, 1)
    result["passed"] = bool(child.returncode == 0 and before and before == after and result["ce"] == "true"
                            and len(success) >= 2 and reads[-1].endswith(" status=0 sys.boot_completed=1")
                            and success[-1] - success[0] >= args.stable_seconds
                            and waits and not limits and not any(health.values()))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("vm", "root", "report"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--runs", type=int, default=10)
    parser.add_argument("--vcpus", type=int, default=4)
    parser.add_argument("--stable-seconds", type=int, default=150)
    parser.add_argument("--timeout", type=int, default=540)
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("native Apple Silicon macOS required")
    if min(args.runs, args.vcpus, args.stable_seconds) < 1 or args.timeout <= args.stable_seconds:
        parser.error("invalid run count, vCPU count or duration")
    args.vm, args.root = args.vm.absolute(), args.root.resolve()
    args.report.mkdir(mode=0o700)
    results = []
    report = dict(vm=str(args.vm), sha256=digest(args.vm), root=str(args.root), vcpus=args.vcpus,
                  stable_seconds=args.stable_seconds, requested=args.runs, runs=results)
    for i in range(1, args.runs + 1):
        entry = attempt(args, args.report / f"{i:02}")
        if digest(args.vm) != report["sha256"]:
            entry.update(passed=False, error="binary changed")
        results.append(entry)
        tmp = args.report / "results.tmp"
        tmp.write_text(json.dumps(report, indent=2) + "\n")
        tmp.replace(args.report / "results.json")
        print(json.dumps(entry), flush=True)
        if not entry["passed"]:
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
