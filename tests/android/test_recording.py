"""Integration test for VMIA recording on Apple Silicon. Runs only native HV."""
from contextlib import closing
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time


def check(vm, tmp):
    here = Path(__file__).resolve().parent
    tools = here.parents[1] / "runtime/tools"
    sys.path.insert(0, str(tools))
    from trace_report import Elf, android_frames, summarize
    root = tmp / "fixtures"
    root.mkdir()
    home = tmp / "home"
    home.mkdir()
    env = dict(os.environ, VMIA_HOME=str(home))

    def cli(*args):
        return subprocess.check_output([vm, *args], env=env, timeout=40)

    def query(kind, path, *args):
        return json.loads(cli("trace", kind, path, *args, "--json"))

    for program in ("devices", "record_wait", "boot_kernel", "timerfd_cancel_on_set", "hv_sched_wake",
                    "hv_poll_local", "hv_map_range", "hv_vma", "hv_maps"):
        base = here.parent / "elf-runtime/fixtures" if program.startswith(("timerfd", "hv_")) else here
        subprocess.run(["zig", "cc", "-target", "aarch64-linux-musl", "-static", "-O2", "-UNDEBUG", "-Wall",
                        "-Wextra", "-Werror", base / (program + ".c"), "-o", root / program], check=True)
    run = ["run", "--engine", "hv", "--debug", "aarch64-4k", "--root", str(root) + ":immutable"]
    cli(*run, "/hv_maps")
    # A supervisor-requested stop, a signal to the supervisor and a worker
    # death can have the same shell status. Attribute them in the recording.
    for mode in ("control", "interrupt", "worker", "supervisor"):
        log = tmp / (mode + ".vmtrace")
        with subprocess.Popen([vm, *run, "--name", mode, "--record", log, "/record_wait", "--supervised"],
                              env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
            assert child.stdout.readline().strip() == b"waiting"
            start = query("timeline", log, "--kind", "instance.member_start")["events"][0]
            supervisor, member = start["supervisor_pid"], start["member_pid"]
            assert supervisor > 1 and member > 1 and supervisor != member
            if mode == "control":
                cli("stop", mode)
            else:
                # Scope signals to the test subprocess tree.
                def parent(pid):
                    return int(subprocess.check_output(["ps", "-p", str(pid), "-o", "ppid="]))
                if supervisor <= 1 or member <= 1 or parent(supervisor) != child.pid or parent(member) != supervisor:
                    raise AssertionError("unexpected supervisor or member PID")
                if mode == "interrupt":
                    os.kill(supervisor, signal.SIGTERM)
                elif mode == "supervisor":
                    # The launcher must still write to the original recording.
                    original = log
                    log = original.rename(tmp / "moved.vmtrace")
                    original.write_bytes(b"replacement")
                    # Leave stdin open. Closing it would release the fixture
                    # even if it never noticed the supervisor's death.
                    with closing(select.kqueue()) as queue:
                        watch = select.kevent(member, filter=select.KQ_FILTER_PROC,
                                              flags=select.KQ_EV_ADD | select.KQ_EV_ONESHOT,
                                              fflags=select.KQ_NOTE_EXIT)
                        queue.control([watch], 0)
                        os.kill(supervisor, signal.SIGKILL)
                        observed = queue.control(None, 1, 5)
                        assert observed and observed[0].ident == member and observed[0].fflags & select.KQ_NOTE_EXIT
                else:
                    os.kill(member, signal.SIGKILL)
            status = child.wait(timeout=25)
            _, err = child.communicate(timeout=10)
            assert status == (125 if mode == "supervisor" else 137), (mode, status, err)
        events = query("timeline", log, "--kind", "instance.")["events"]
        assert [e["args"] for e in query("export", log, "--kind", "instance.")["traceEvents"]] == events
        assert all(e["supervisor_pid"] == supervisor and e["pid"] == e["tid"] == 0 for e in events)
        reaped, = [e for e in events if e["event"] == "instance.supervisor_exit"]
        assert reaped["observer_pid"] == child.pid and reaped["comm"] == "launcher"
        assert reaped["member_pid"] == reaped["sender_pid"] == reaped["result"] == 0
        assert all(e["observer_pid"] == supervisor for e in events if e["comm"] == "supervisor")
        if mode == "supervisor":
            assert original.read_bytes() == b"replacement"
            assert reaped["cause"] == "signaled" and reaped["host_signal"] == signal.SIGKILL
            # EOF and waitpid are independently observed, in either order.
            lost, = [e for e in events if e["event"] == "instance.worker_end"]
            assert lost["comm"] == "worker" and lost["observer_pid"] == lost["member_pid"] == member
            assert lost["cause"] == "supervisor_lost" and lost["result"] == 125 and not lost["host_signal"]
            assert len(events) == 3 and events[0] == start, events
            continue
        assert events[-1] == reaped and not any(e["event"] == "instance.worker_end" for e in events)
        assert reaped["cause"] == "exited" and reaped["host_signal"] == 0
        exit_event, = [e for e in events if e["event"] == "instance.member_exit"]
        assert exit_event["member_pid"] == member and exit_event["host_signal"] == signal.SIGKILL
        stop, = [e for e in events if e["event"] == "instance.stop"]
        if mode == "worker":
            assert stop["cause"] == "cleanup" and events.index(exit_event) < events.index(stop)
        else:
            assert stop["cause"] == mode, events
            kill, = [e for e in events if e["event"] == "instance.terminate"]
            assert events.index(stop) < events.index(kill) < events.index(exit_event)
            assert not kill["result"] and kill["member_pid"] == member
            if mode == "interrupt":
                assert stop["host_signal"] == signal.SIGTERM and stop["sender_pid"] in (0, os.getpid())
    # Same shell status as a host SIGKILL. A guest signal reaches the
    # worker's default action before the host observes signal death.
    for arg, cause, outcome, sig, result in (
            ("--exit-137", "guest_end", "exited", 0, 137),
            ("--self-kill", "guest_signal", "signaled", signal.SIGKILL, 0)):
        log = tmp / (arg + ".vmtrace")
        ended = subprocess.run([vm, *run, "--record", log, "/record_wait", arg], env=env, timeout=20)
        assert ended.returncode == 137
        events = query("timeline", log, "--kind", "instance.")["events"]
        report, = [e for e in events if e["event"] == "instance.worker_end"]
        observed, = [e for e in events if e["event"] == "instance.member_exit"]
        assert report["cause"] == cause and observed["cause"] == outcome
        assert report["result"] == 137 and observed["result"] == result
        assert report["host_signal"] == observed["host_signal"] == sig
        assert events.index(report) < events.index(observed)
    # A local stream has no host fd. With stdin at EOF, polling fd 0 by
    # mistake would generate thousands of retries during this single wait.
    local = tmp / "local.vmtrace"
    subprocess.run([vm, *run, "--record", local, "/hv_poll_local"], env=env,
                   stdin=subprocess.DEVNULL, check=True, timeout=20)
    timeline = query("timeline", local)
    assert not any(timeline["metadata"][k] for k in ("lost", "gaps", "overwritten"))
    ready = [e for e in timeline["events"] if e["event"] == "sched.ready" and e["syscall"] == "pselect6"]
    assert ready and ready[-1]["reason"] == "timer" and len(ready) <= 2, ready
    assert all(e["duration_ns"] > 0 for e in ready)
    # Keep both participants in one small, unwrapped full recording.
    pair = tmp / "pair.vmtrace"
    cli(*run, "--debug", "hv-vcpus=1", "--record", pair, "--record-full", "/hv_sched_wake", "0", "8")
    events = query("timeline", pair)
    assert not any(events["metadata"][k] for k in ("lost", "gaps", "overwritten"))
    summary = summarize(events, query("waits", pair))
    assert summary["scheduling"]["with_producer"] and summary["longest_queue"]
    assert sum(edge["count"] for edge in summary["wake_edges"]) == summary["scheduling"]["with_producer"]
    assert any(e["event"] == "sched.slice" and e["syscalls"] for e in events["events"])
    participants = {e["identity"]: e["tid"] for e in events["events"] if e["event"] == "task.start"}
    for e in events["events"]:
        if e["event"] == "sched.wake":
            assert participants[e["waker_identity"]] == e["peer_tid"] != e["tid"]
        if e["event"] == "sched.execution":
            assert e["entries"] > 0 and e["engine_wall_ns"] > 0
    assert summary["latency"]["sched.engine_cpu"]["count"] > 0
    assert summary["vma"]["read_lock"]["calls"] > 0
    assert summary["vma"]["write_lock"]["calls"] > 0
    # The scheduler pair takes few MM write locks, which can individually
    # measure zero clock ticks. Check elapsed time over a bounded batch of
    # mmap/munmap pairs instead. Keep the full trace small enough not to wrap.
    locks = tmp / "placement-locks.vmtrace"
    cli(*run, "--record", locks, "--record-full", "/hv_vma", "128", "64", "gaps")
    history = query("timeline", locks)
    assert not any(history["metadata"][k] for k in ("lost", "gaps", "overwritten"))
    writes = summarize(history, query("waits", locks))["vma"]["write_lock"]
    assert writes["calls"] >= 128 and writes["acquire_ns"] > 0, writes
    for page in ("4k", "16k"):
        mapped = tmp / f"map-{page}.vmtrace"
        opts = ["--debug", "aarch64-4k"] if page == "4k" else []
        cli("run", "--engine", "hv", *opts, "--root", str(root) + ":immutable",
            "--record", mapped, "/hv_map_range")
        events = query("timeline", mapped)
        assert not any(events["metadata"][k] for k in ("lost", "gaps", "overwritten"))
        summary = summarize(events, query("waits", mapped))
        vma = summary["vma"]
        assert vma["access"]["calls"] and vma["search"]["peak_regions"] > 0
        assert "read_lock" not in vma and "write_lock" not in vma
        samples = [e for e in events["events"] if e["event"] == "memory.vma"]
        assert all(not e["call"] and not e["wait"] for e in samples)
        assert [e["args"] for e in query("export", mapped, "--kind", "memory.vma")["traceEvents"]] == samples
        totals = summary["mapping"]
        assert totals["batches"] > 0 and not totals["failures"], totals
        assert totals["map_bytes"] >= 32 << 20 and totals["map_ns"] > 0
        assert totals["map_calls"] < totals["map_bytes"] // 16384
        assert [e["args"] for e in query("export", mapped, "--kind", "memory.map")["traceEvents"]] == [
            e for e in events["events"] if e["event"] == "memory.map"]
    # A single dispatch can end with exit_group. Its access counts must
    # survive teardown and grow logarithmically with the fragmented table.
    fragmented = tmp / "vma.vmtrace"
    cli(*run, "--record", fragmented, "/hv_vma", "1024", "2048")
    history = query("timeline", fragmented)
    assert not any(history["metadata"][k] for k in ("lost", "gaps", "overwritten"))
    accesses = summarize(history, query("waits", fragmented))["vma"]["access"]
    assert accesses["peak_regions"] >= 1024 and accesses["calls"] >= 2048, accesses
    assert accesses["probes"] < 16 * accesses["calls"], accesses
    shared = tmp / "vma-shared.vmtrace"
    cli(*run, "--record", shared, "/hv_vma", "1024", "256", "shared")
    events = query("timeline", shared)
    assert not any(events["metadata"][k] for k in ("lost", "gaps", "overwritten", "missing_states"))
    work = summarize(events, query("waits", shared))["vma"]
    for name in ("object_key", "object_ref"):
        counter = work[name]
        assert counter["calls"] >= 256 and 0 < counter["probes"] < 4 * counter["calls"], counter
    assert work["object_ref"]["peak_regions"] >= 1024
    # Exercise both dense VMAs and many small holes. Each hint either
    # collides or lacks space, and the top-down search must skip the
    # fragmented range. Bound the work independently of machine speed.
    for mode in ("dense", "gaps"):
        path = tmp / f"placement-{mode}.vmtrace"
        cli(*run, "--record", path, "/hv_vma", "1024", "256", mode)
        events = query("timeline", path)
        assert not any(events["metadata"][k] for k in ("lost", "gaps", "overwritten", "missing_states"))
        work = summarize(events, query("waits", path))["vma"]
        for op in ("hint", "search"):
            counter = work[op]
            assert counter["calls"] >= 256 and counter["peak_regions"] >= 512, counter
            bound = 12 if mode == "dense" else 48
            assert 0 < counter["probes"] < bound * counter["calls"], counter
        # Local edits may stage adjacent VMAs. Neither the old index nor
        # the entire region list should be copied on each operation.
        edits = work["region_edit"]
        assert edits["calls"] >= 512 and edits["index_bytes"] == 0, edits
        assert 0 < edits["region_bytes"] < 1024 * edits["calls"], edits
        updates = work["gap_update"]
        assert updates["calls"] >= 512 and 0 < updates["rebuilds"] < updates["calls"], updates
        assert updates["recomputed"] > 0
        # Creating the holes also counts. Rebuilding after each split
        # would make setup quadratic even if every query stayed cheap.
        assert updates["rebuilds"] < 8 and updates["recomputed"] < 64 * updates["calls"], updates
        exported = query("export", path, "--kind", "memory.vma")["traceEvents"]
        assert [e["args"] for e in exported] == [e for e in events["events"] if e["event"] == "memory.vma"]
    # Shared pipe closure races with the scheduler borrowing the socket
    # poll array. All mixed poll owners must resume and see EOF.
    for slots in ("1", "4"):
        cli(*run, "--debug", "hv-vcpus=" + slots, "/hv_sched_wake", "32", "64", "native")
    # Pipe traffic must not wake the unrelated gate reader every round.
    # Track a single sleeper so shard wrap cannot hide a broadcast storm.
    for slots in ("1", "4"):
        wake = tmp / f"wake-{slots}.vmtrace"
        cli(*run, "--debug", "hv-vcpus=" + slots, "--record", wake, "--record-tid", "2",
            "/hv_sched_wake", "16", "64")
        timeline = query("timeline", wake)
        assert not any(timeline["metadata"][k] for k in ("lost", "gaps", "overwritten"))
        slices = [e for e in timeline["events"] if e["event"] == "sched.slice"]
        assert slices and any(e["outcome"] == "park" for e in slices)
        assert all(e["off_cpu_ns"] == max(0, e["duration_ns"] - e["cpu_ns"]) and
                   e["queue_ns"] >= 0 and e["sync_ns"] <= e["duration_ns"] and
                   e["tx"] == e["parent"] == e["object"] == 0 for e in slices)
        exported = query("export", wake, "--kind", "sched.slice")["traceEvents"]
        assert [e["args"] for e in exported] == slices
        report = summarize(timeline, query("waits", wake))
        for field in ("cpu", "queue", "sync", "off_cpu"):
            samples = [e[field + "_ns"] for e in slices]
            stats = report["latency"]["sched." + field]
            assert stats["count"] == len(samples) and stats["total_ns"] == sum(samples)
            assert stats["slowest"]["ns"] == max(samples)
        wakes = [e for e in timeline["events"] if e["event"] == "sched.ready" and e["reason"] == "blocker"]
        assert len(wakes) <= 2, len(wakes)
    kernel = tmp / "boot.vmtrace"
    cli(*run, "--debug", "boot-clock", "--record", kernel, "/boot_kernel")
    seen = {e["event"] for e in query("timeline", kernel)["events"]}
    assert {"memory.oom_adj", "power.stats", "power.acquire", "power.release", "futex.wake"} <= seen, seen
    pools = query("timeline", kernel, "--resource", "power.sources")["events"]
    assert len(pools) == 1 and pools[0]["used"] == pools[0]["capacity"] == 128
    assert pools[0]["requested"] == 1 and pools[0]["unit"] == "slots"
    cli(*run, "/boot_kernel", "namespaces")
    cli(*run, "/boot_kernel", "psi")
    legacy = tmp / "psi.vmtrace"
    cli(*run, "--debug", "psi-5.10", "--record", legacy, "/boot_kernel", "psi", "legacy")
    assert any(e["event"] == "memory.psi" and e["flags"] & 4 and e["object"] == 1000000
               for e in query("timeline", legacy)["events"])
    cli(*run, "/timerfd_cancel_on_set", "expire")
    path = tmp / "devices.vmtrace"
    cli(*run, "--trace=binder", "--record", path, "--record-full", "/devices", "--check-trace")
    result = query("timeline", path)
    m = result["metadata"]
    assert not any(m[k] for k in ("lost", "gaps", "overwritten", "missing_states")), m
    events = result["events"]
    assert m["origin_ns"] <= events[0]["time_ns"] <= events[-1]["time_ns"] <= m["observed_ns"]
    assert len({(e["source"], e["seq"]) for e in events}) == len(events)
    assert not query("waits", path)["events"]
    names = {e["event"] for e in events}
    assert {"binder.queue", "binder.deliver", "binder.reply", "binder.notify", "binder.fail",
            "binder.notice_queue", "binder.notice", "sys.retry", "sched.ready", "hv.enter"} <= names
    limits = [e for e in events if e["event"] == "resource.limit"]
    assert [(e["resource"], e["capacity"], e["requested"]) for e in limits] == [
        ("binder.mapping", 131072, 131080), ("binder.async", 65536, 65640)], limits
    assert all(e["unit"] == "bytes" and e["result"] == -28 and
               e["used"] == e["tx"] == e["parent"] == 0 for e in limits)
    assert query("timeline", path, "--resource", "binder.mapping")["events"] == limits[:1]
    assert [e["args"] for e in query("export", path, "--kind", "resource.limit")["traceEvents"]] == limits
    queues = {e["tx"]: e for e in events if e["event"] == "binder.queue"}
    notices = {e["tx"]: e for e in events if e["event"] == "binder.notice_queue"}
    for e in events:
        if e["event"] == "binder.reply":
            assert not queues[e["parent"]]["flags"] & 1
        if e["event"] == "binder.notice":
            assert notices[e["tx"]]["object"] == e["object"] != 0
    tx = next(e["parent"] for e in events if e["event"] == "binder.reply")
    linked = query("timeline", path, "--tx", str(tx))["events"]
    assert {"binder.queue", "binder.deliver", "binder.reply"} <= {e["event"] for e in linked}
    entries = [(e["identity"], e["call"]) for e in events if e["event"] == "sys.enter"]
    assert len(entries) == len(set(entries))
    assert all((e["identity"], e["call"]) in entries for e in events if e["event"] == "sys.retry")
    exported = query("export", path)["traceEvents"]
    assert {"i", "X", "s", "f"} <= {e["ph"] for e in exported}
    assert all(e.get("dur", 0) >= 0 for e in exported)
    report = json.loads(subprocess.check_output(
        [sys.executable, "-B", tools / "trace_report.py", vm, path], timeout=20))
    assert report["limits"]["binder.mapping"]["last"] == limits[0]
    assert report["latency"]["binder.queue"]["count"] == len(queues)
    assert report["latency"]["binder.service"]["count"] == len([e for e in events if e["event"] == "binder.reply"])
    assert report["latency"]["hv.slice"]["count"] and report["hv_exit_reasons"]
    assert report["latency"]["sched.runnable"]["p95_ns"] >= 0
    short = tmp / "short"
    short.write_bytes(b"bad recording")
    for command in (["trace", "timeline", short], [*run, "--record", path, "/devices"]):
        status = subprocess.run([vm, *command], env=env, capture_output=True, timeout=15)
        assert status.returncode, command
    assert query("timeline", path)["metadata"]["session"] == m["session"]

    pending = tmp / "binder.vmtrace"
    with subprocess.Popen([vm, *run, "--record", pending, "/devices", "--delay-reply"],
                          env=env, stdout=subprocess.PIPE) as child:
        assert child.stdout.readline().strip() == b"reply pending"
        for _ in range(20):
            waits = query("waits", pending)["events"]
            caller = next((e for e in waits if e["dependency"] == "binder-thread"), None)
            if caller:
                chain = query("waits", pending, "--chain", str(caller["tid"]))["events"]
                if len(chain) == 2:
                    break
            time.sleep(0.02)
        assert caller and len(chain) == 2, waits
        assert chain[0]["peer_tid"] == chain[1]["tid"] and chain[0]["tx"]
        assert child.wait(timeout=30) == 0
    assert not query("waits", pending)["events"]
    ended = query("timeline", pending, "--kind", "instance.member_exit")["events"]
    assert len(ended) == 1 and ended[0]["cause"] == "exited" and ended[0]["result"] == 0, ended
    reported, = query("timeline", pending, "--kind", "instance.worker_end")["events"]
    assert reported["cause"] == "guest_end" and reported["result"] == 0
    assert reported["observer_pid"] == ended[0]["member_pid"] and reported["time_ns"] <= ended[0]["time_ns"]

    live = tmp / "live.vmtrace"
    with subprocess.Popen([vm, *run, "--name", "record-wait", "--record", live, "--record-full", "--record-tid", "1", "/record_wait"],
                          env=env, stdout=subprocess.PIPE) as child:
        assert child.stdout.readline().strip() == b"waiting"
        assert int(cli("exec", "record-wait", "/record_wait", "--probe")) >= 32768
        for _ in range(20):
            waits = query("waits", live, "--chain", "1")["events"]
            if waits and waits[0]["dependency"] == "futex":
                break
            time.sleep(0.02)
        assert waits and waits[0]["dependency"] == "futex", waits
        assert waits[0]["deadline_ns"] > waits[0]["time_ns"]
        saved = dict(metadata={"session": "fixture"}, events=waits)
        image = Elf(root / "record_wait", 0)
        frames = android_frames('----- pid 1 at test -----\n"sample" tid=77\n | sysTid=1\n  at sample.wait()\n')
        assert (1, 77) not in frames
        annotated = summarize(saved, saved, images=[(waits[0]["process"], image)], frames=frames)
        row = annotated["waits"][0]
        assert row["anr_frames"] == ["at sample.wait()"] and row.get("symbol", "").startswith("record_wait!"), row
        assert image.lookup(0) is None
        assert child.wait(timeout=30) == 0
    after = query("timeline", live)
    assert after["metadata"]["overwritten"] > 0
    assert {e["tid"] for e in after["events"]} == {1}
    assert not query("waits", live)["events"]
    print("VMIA recording: Binder, live futex, scheduler retries, wrap, filters and Perfetto OK")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(str(Path(sys.argv[1]).resolve()), Path(directory))
