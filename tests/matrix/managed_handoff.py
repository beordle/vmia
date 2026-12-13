"""Exercise the durable authority and two isolated VMIA_HOME endpoints."""

import contextlib
import json
import os
from pathlib import Path
import shlex
import sqlite3
import subprocess
import sys
import tempfile
import threading

TOOLS = Path(__file__).resolve().parents[2] / "runtime/tools"
sys.path.insert(0, str(TOOLS))
from handoff import Authority, require  # noqa: E402


def denied(fn):
    try:
        fn()
    except (RuntimeError, sqlite3.IntegrityError):
        return
    raise RuntimeError("stale request accepted")


def ledger(store):
    db = Authority(store, True)
    db.db.execute("INSERT INTO head VALUES(1,0,'a','pack','','active')")
    db.reserve(0, "lost", "")
    db.transition("lost", "preparing", "cancelled")
    denied(lambda: db.reserve(0, "lost", ""))
    denied(lambda: db.transition("lost", "preparing", "retiring"))
    db.reserve(0, "move", "")
    denied(lambda: db.transition("move", "preparing", "retiring"))
    cut = db.bind("move", "abc")
    denied(lambda: db.bind("move", "def"))
    db.transition("move", "preparing", "retiring")
    # Lost source acknowledgement leaves neither side eligible for a new grant.
    other = Authority(store)
    denied(lambda: other.transition("move", "preparing", "cancelled"))
    denied(lambda: other.grant("move", cut["target"]))
    denied(lambda: db.transition("move", "retiring", "committed"))
    other.observe_exit("wrong-owner", 0)
    other.observe_exit("a", 125)
    denied(lambda: db.transition("move", "retiring", "committed"))
    other.observe_exit("a", 0)
    db.transition("move", "retiring", "committed")
    db.db.close()  # lose the reply to commit
    require(other.head()["owner"] == cut["target"], "wrong owner after reopening")
    denied(lambda: other.transition("move", "retiring", "committed"))
    other.grant("move", "replacement")
    stale = Authority(store)
    denied(lambda: stale.grant("move", cut["target"]))
    stale.observe_exit(cut["target"], 0)
    require(other.check(1, "active")["owner"] == stale.receipt("move")["target"] == "replacement",
            "stale standby affected grant")
    denied(lambda: other.reserve(0, "old", ""))
    other.reserve(1, "slow", "")
    stale.observe_exit("replacement", 0)
    require(other.check(1, "finished")["owner"] == "replacement"
            and other.receipt("slow")["phase"] == "cancelled", "exit during preparation lost")
    denied(lambda: other.bind("slow", "abc"))
    denied(lambda: other.transition("slow", "preparing", "cancelled"))


def fail_sync():
    """Hold the controller's file sync until a real standby reports READY."""
    import handoff
    ready = threading.Event()
    stage = handoff.stage

    def observe(*args):
        stage(*args)
        ready.set()

    def fail(fd):
        require(ready.wait(20), "sync did not overlap standby preparation")
        raise OSError("injected sync failure after READY")

    handoff.stage = observe
    handoff.os.fsync = fail
    try:
        handoff.main()
    except OSError as error:
        sys.exit(str(error))
    raise AssertionError("failed sync allowed handoff")


def exercise(work, vmia, pack):
    store = work / "workspace"
    script = [sys.executable, str(TOOLS / "handoff.py")]
    env = dict(os.environ, VMIA_HOME=str(work / "home"))
    base = ["--store", store, "--vmia", vmia, "--root", pack]
    move = [*script, "move", *base, "--revision", "0", "--lazy"]
    # Each side sees a different name registry. Only framed bytes cross this pipe.
    agent = work / "endpoint"
    cache = ["--cache", str(work / "active-bases")]
    agent.write_text("#!/bin/sh\nexport VMIA_HOME=" + shlex.quote(str(work / "remote")) +
                     '\nif [ "$1" = send ]; then exec ' + shlex.join([*script, "send", "--vmia", vmia, *cache]) +
                     "; fi\nexec " + shlex.join(script) + ' "$1" --vmia ' + shlex.quote(vmia) +
                     ' --root ' + shlex.quote(pack) + ' --lazy ' + shlex.join(cache) + '\n')
    agent.chmod(0o700)
    with contextlib.ExitStack() as stack:
        def launch(argv, stderr=None):
            proc = subprocess.Popen(argv, env=env, stdout=subprocess.PIPE, stderr=stderr)
            stack.enter_context(proc)
            stack.callback(lambda: proc.kill() if proc.poll() is None else None)
            return proc

        # Keep both processes alive through all rejection and race checks.
        # A fixed number of ticks can expire before the return on a busy host.
        source = launch([*script, "run", *base, "--", "/usr/bin/counter", "--fork", "--shared-image", "--soak"])
        require(source.stdout.readline() == b"tick 1\n", "source did not start")
        # A target that cannot prepare must not interrupt the running source.
        changed = work / "wrong.pack"
        changed.write_bytes(Path(pack).read_bytes() + b"x")
        mismatch = subprocess.run([*script, "move", "--store", store, "--vmia", vmia,
                                   "--root", changed, "--revision", "0"], env=env, capture_output=True, timeout=15)
        require(mismatch.returncode and b"wrong target pack" in mismatch.stderr and not mismatch.stdout
                and not list(store.glob("*.snap")), "wrong root reached the source cut")
        failed = subprocess.run([*move, "--to", "/usr/bin/false"], env=env, capture_output=True, timeout=30)
        require(failed.returncode and not failed.stdout, "unexpected grant")
        state = json.loads(subprocess.check_output([*script, "status", "--store", store], env=env))
        auth = Authority(store)
        require(auth.receipt(state["last_attempt"])["phase"] == "cancelled", "lost cancellation")
        require(source.stdout.readline() == b"tick 2\n", "source did not resume")
        # Race independent controllers before either one gets the frozen cut.
        contenders = [launch([*move, "--to", agent]) for _ in range(2)]
        require(source.wait(timeout=20) == 0, "source did not retire")
        prefix = [b"tick 1", b"tick 2", *source.stdout.read().splitlines()]
        # Read either a tick or EOF from each, independent of scheduling order.
        outputs = [(p, p.stdout.readline().strip()) for p in contenders]
        winners = [(p, line) for p, line in outputs if line.startswith(b"tick ")]
        require(len(winners) == 1, "expected exactly one running target")
        target, first = winners[0]
        for proc, line in outputs:
            if proc is not target:
                require(not line and proc.wait(timeout=10) != 0, "competing transfer was accepted")
        stale = subprocess.run(move, env=env, capture_output=True, timeout=10)
        require(stale.returncode and b"stale revision" in stale.stderr, "stale owner allowed")
        # A return agent may already be connected when local pinning fails.
        # It must not freeze or retire the remote guest in that case.
        before = set(store.glob("*.snap"))
        wrong = subprocess.run([*script, "move", "--store", store, "--vmia", vmia, "--root", changed,
                                "--revision", "1"], env=env, capture_output=True, timeout=15)
        require(wrong.returncode and b"wrong target pack" in wrong.stderr and not wrong.stdout and
                set(store.glob("*.snap")) == before and target.poll() is None, "return pin failure reached source")
        auth.check(1, "active")
        # Even a ready receiver must be discarded if the authority cannot persist
        # the reconstructed file. The same source must be able to retry.
        head = auth.head()
        failed = subprocess.run([sys.executable, __file__, "fail-sync", "move", *base, "--revision", "1"],
                                env=env, capture_output=True, timeout=45)
        require(failed.returncode and not failed.stdout and b"injected sync failure after READY" in failed.stderr,
                f"missed sync failure: {failed.stderr!r}")
        attempt = auth.db.execute("SELECT attempt FROM receipt ORDER BY rowid DESC LIMIT 1").fetchone()[0]
        require(auth.head() == head and auth.receipt(attempt)["phase"] == "cancelled" and target.poll() is None,
                "sync failure retired source or spent grant")
        print("managed handoff: failed sync after READY cancelled, source retained ownership")
        # Move the very same guest back via the endpoint's send operation.
        back = launch([*script, "move", *base, "--revision", "1", "--timings"], stderr=subprocess.PIPE)
        returned = back.stdout.readline().strip()
        if not returned:
            raise RuntimeError(f"return failed before output: {back.stderr.read()!r}")
        require(returned.startswith(b"tick "), "returned guest did not continue")
        home = auth.check(2, "active")
        subprocess.run([vmia, "exec", home["owner"], "/usr/bin/counter", "--finish"], env=env,
                       check=True, timeout=15)
        middle = [first, *target.stdout.read().splitlines()]
        statuses = target.wait(timeout=30), back.wait(timeout=30)
        suffix = [returned, *back.stdout.read().splitlines()]
        diagnostics = back.stderr.read().decode(errors="replace")
        require(statuses == (0, 0), f"round trip failed {statuses}: {diagnostics} {prefix} {middle} {suffix}")
        lines = prefix + middle + suffix
        ticks = [f"tick {i}".encode() for i in range(1, len(lines))] + [b"DONE"]
        require(lines == ticks, f"counter discontinuity {prefix} {middle} {suffix}")
        require(auth.check(2, "finished")["endpoint"] == "", "wrong endpoint after return")
        reports = [json.loads(row[len("handoff timing "):]) for row in diagnostics.splitlines()
                   if row.startswith("handoff timing ")]
        require(len(reports) == 1, "expected one timing report")
        timing = reports[0]
        require(0 < timing["received_bytes"] <= timing["snapshot_bytes"] and not timing["sent_bytes"],
                "wrong return byte count")
        require(not list((work / "active-bases").iterdir()), "retired instance retained its base")
        snapshot = auth.db.execute("SELECT attempt FROM receipt WHERE base=1 AND phase='granted'").fetchone()
        require(timing["snapshot_bytes"] == (store / (snapshot[0] + ".snap")).stat().st_size, "wrong cut size")
        require(timing["request_to_grant_ms"] >= timing["received_to_grant_ms"] >=
                timing["stage_to_ready_ms"] + timing["ready_to_grant_ms"] >= 0, "invalid handoff timing")
        require(0 <= timing["sync_tail_ms"] <= timing["sync_ms"] <= timing["request_to_grant_ms"],
                "invalid sync timing")
        require(timing["request_ns"] <= timing["retire_ns"] <= timing["witness_ns"] <= timing["grant_ns"]
                and timing["exit_polls"] >= 0 and timing["exit_wait_ms"] ==
                (timing["witness_ns"] - timing["retire_ns"]) // 1_000_000, "invalid exit timing")
        print("managed handoff: aborted standby, source resumed, two transfers, one continuous counter")


def lost_reply(work, vmia, pack):
    store = work / "crash"
    env = dict(os.environ, VMIA_HOME=str(work / "home"))
    script = [sys.executable, str(TOOLS / "handoff.py")]
    base = ["--store", store, "--vmia", vmia, "--root", pack]
    crash = Path(__file__).with_name("crash_after_commit.py")
    with subprocess.Popen([*script, "run", *base, "--", "/usr/bin/counter"],
                          stdout=subprocess.PIPE, env=env) as source:
        require(source.stdout.readline() == b"tick 1\n", "source did not start")
        outcome = subprocess.run([sys.executable, crash, TOOLS, "move", *base, "--revision", "0"],
                                 env=env, capture_output=True, timeout=30)
        require(outcome.returncode == 77 and not outcome.stdout, f"failed crash injection: {outcome}")
        require(source.wait(timeout=10) == 0, "source still running")
        prefix = [b"tick 1", *source.stdout.read().splitlines()]
    status = json.loads(subprocess.check_output([*script, "status", "--store", store], env=env))
    require(status["phase"] == "committed", "lost decision")
    attempt = status["last_attempt"]
    resume = [*script, "resume", *base, "--attempt", attempt]
    snap = store / (attempt + ".snap")
    size = snap.stat().st_size
    with snap.open("ab") as stream:
        stream.write(b"x")
    bad = subprocess.run(resume, env=env, capture_output=True, timeout=10)
    require(b"snapshot changed" in bad.stderr and not bad.stdout, "wrong cut granted")
    with snap.open("rb+") as stream:
        stream.truncate(size)
    with subprocess.Popen(resume, env=env, stdout=subprocess.PIPE) as winner:
        first = winner.stdout.readline().strip()
        replay = subprocess.run(resume, env=env, capture_output=True, timeout=10)
        require(replay.returncode and b"unspent" in replay.stderr and not replay.stdout, "grant replay")
        ticks = [*prefix, first, *winner.stdout.read().splitlines()]
        require(winner.wait(timeout=15) == 0 and ticks == [f"tick {i}".encode() for i in range(1, 13)] +
                [b"DONE"], "failed to resume exact cut")
    print("managed handoff: lost commit reply, wrong cut rejected, recovered once, grant replay denied")


if __name__ == "__main__":
    if sys.argv[1] == "fail-sync":
        del sys.argv[1]
        fail_sync()
    with tempfile.TemporaryDirectory(dir="/tmp") as directory:
        ledger(Path(directory) / "ledger")
        exercise(Path(directory), *sys.argv[1:])
        lost_reply(Path(directory), *sys.argv[1:])
