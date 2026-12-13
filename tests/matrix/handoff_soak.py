"""One forked writer, two registries, N consecutive round trips, no retries."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
TOOLS = HERE if (HERE / "handoff.py").exists() else HERE.parents[1] / "runtime/tools"
sys.path.insert(0, str(TOOLS))
from handoff import Authority, require  # noqa: E402


def emit(**fields):
    print("soak", json.dumps(fields, sort_keys=True), flush=True)


def timeout(*_):
    raise TimeoutError("no progress within the handoff deadline")


def exercise(root, vmia, pack, rounds, remote, cpu, listener=None):
    tool = [sys.executable, str(TOOLS / "handoff.py")]
    store = root / "ledger"
    base = ["--store", store, "--vmia", vmia, "--root", pack]
    env = dict(os.environ, VMIA_HOME=str(root / "home"))
    endpoint = root / "endpoint"
    if remote:
        command = 'exec ' + shlex.join([sys.executable, str(HERE / "live_handoff.py"), "endpoint"]) + ' "$1"'
        if listener:
            command += " " + shlex.quote(listener)
    else:
        command = f"""export VMIA_HOME={shlex.quote(str(root / 'peer'))}
if [ "$1" = receive ]; then
    mode=$(cat {shlex.quote(str(root / 'mode'))})
    pack={shlex.quote(str(pack))}
    if [ "$mode" = reject ]; then pack="$pack:ro"; fi
    set -- "$1" --root "$pack"
    if [ "$mode" = lazy ]; then set -- "$@" --lazy; fi
fi
exec {shlex.join(tool)} "$@" --cache {shlex.quote(str(root / 'active-bases'))} --vmia {shlex.quote(str(vmia))}"""
    endpoint.write_text("#!/bin/sh\nset -eu\n" + command + "\n")
    endpoint.chmod(0o700)
    processes = {}
    auth = None
    tick = revision = 0
    phase = "start"
    gaps = []
    mode = Path("mode") if remote else root / "mode"

    def launch(cmd, tag):
        log = root / (tag + ".log")
        with log.open("wb") as errors:
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errors, env=env, start_new_session=True)
        processes[proc] = log
        return proc

    def read_tick(line):
        nonlocal tick
        require(line == f"tick {tick+1}\n".encode(), f"expected tick {tick+1}, got {line!r}")
        tick += 1

    def consume(proc, code=0):
        status = proc.wait(timeout=15)
        proc.stdout.close()
        require(status == code, f"{processes[proc].name} exited {status}, expected {code}")
        return processes.pop(proc).read_text(errors="replace")

    def receipt():
        row = auth.db.execute("SELECT attempt FROM receipt ORDER BY rowid DESC LIMIT 1").fetchone()
        return auth.receipt(row[0]) if row else None

    try:
        signal.alarm(90)
        current = launch([*tool, "run", *base, *(["--cpu", cpu] if cpu else []), "--",
                          "/usr/bin/counter", "--fork", "--shared-image", "--soak"], "start")
        read_tick(current.stdout.readline())
        auth = Authority(store)
        for revision in range(2 * rounds):
            signal.alarm(90)
            leg = revision + 1
            forward = revision % 2 == 0
            cycle = revision // 2 + 1
            lazy = forward == (cycle % 2 == 1)
            head = auth.check(revision, "active")
            require(head["endpoint"] == ("" if forward else str(endpoint)), "wrong source endpoint")
            cmd = [*tool, "move", *base, "--revision", str(revision), "--timings"]
            if forward:
                cmd += ["--to", endpoint]
            elif lazy:
                cmd.append("--lazy")
            # Exercise each failure at least once, then every 25 round trips.
            faults = []
            if cycle % 25 == 1:
                if remote:
                    faults = ["drop", "crash"] if forward else ["source-drop"]
                elif forward:
                    faults = ["reject"]
            for phase in faults:
                mode.write_text(phase)
                if remote:
                    Path("fault").unlink(missing_ok=True)
                failed = subprocess.run(cmd, env=env, capture_output=True, timeout=60)
                cut = receipt()
                require(failed.returncode != 0 and not failed.stdout and cut and
                        cut["phase"] == "cancelled" and cut["base"] == revision and
                        cut["source"] == head["owner"] and bool(cut["snapshot"]) == (phase != "source-drop") and
                        auth.head() == head, f"failed rollback: {failed.stderr[-512:]!r}")
                if remote:
                    require(Path("fault").read_text() == phase, "missed fault injection")
                else:
                    require(b"mount mode" in failed.stderr, "missed target rejection")
                read_tick(current.stdout.readline())
                emit(leg=leg, fault=phase, result="cancelled", tick=tick)
            phase = "transfer"
            mode.write_text("lazy" if lazy else "eager")
            restart = not forward and cycle % 25 == 1
            if restart:
                cmd = [sys.executable, HERE / "crash_after_commit.py", TOOLS, *cmd[2:]]
            launched = last = time.monotonic_ns()
            candidate = launch(cmd, str(leg))
            # A failed attempt can leave the source alive indefinitely. Observe
            # both processes while draining the last writes, not just source EOF.
            for line in current.stdout:
                last = time.monotonic_ns()
                read_tick(line)
                if candidate.poll() not in (None, 77 if restart else 0):
                    raise RuntimeError("move exited while source was still writing")
            consume(current)
            phase = "retired"
            if restart:
                require(not candidate.stdout.read(), "output before restart")
                consume(candidate, 77)
                cut = receipt()
                auth.db.close()
                auth = Authority(store)
                auth.check(leg, "committed")
                require(cut["phase"] == "committed" and auth.retired(cut), "missing decision")
                abandoned = cut["target"]
                resume = [*tool, "resume", *base, "--attempt", cut["attempt"]]
                if lazy:
                    resume.append("--lazy")
                candidate = launch(resume, str(leg) + "-resume")
            phase = "first-output"
            read_tick(candidate.stdout.readline())
            observed = time.monotonic_ns()
            gap = round((observed - last) / 1e6)
            timing = {}
            if not restart:
                for line in processes[candidate].read_text(errors="replace").splitlines():
                    if line.startswith(("handoff timing ", "handoff link ")):
                        timing.update(json.loads(line.split(" ", 2)[2]))
                # Both supervisors and the observer share the authority's monotonic clock.
                grant = timing.pop("grant_ns")
                request = timing.pop("request_ns")
                timing.update(launch_to_request_ms=round((request - launched) / 1e6),
                              request_to_first_ms=round((observed - request) / 1e6),
                              grant_to_first_ms=round((observed - grant) / 1e6),
                              source_overlap_ms=round((last - launched) / 1e6))
            gaps.append(gap)
            current = candidate
            phase = "verify"
            new = auth.check(leg, "active")
            cut = receipt()
            require(cut["phase"] == "granted" and cut["base"] == revision and
                    cut["source"] == head["owner"] and cut["target"] == new["owner"] and
                    new["endpoint"] == (str(endpoint) if forward else "") and auth.retired(cut),
                    "owner, grant or exit witness mismatch")
            if restart:
                require(new["owner"] != abandoned, "reused abandoned standby name")
                replay = subprocess.run(resume, env=env, capture_output=True, timeout=10)
                require(replay.returncode and b"unspent" in replay.stderr and not replay.stdout, "grant replay")
                emit(leg=leg, fault="commit-crash", result="resumed-once", tick=tick)
            path = store / (cut["attempt"] + ".snap")
            emit(round=cycle, leg=leg, target="peer" if forward else "home", lazy=lazy,
                 tick=tick, gap_ms=gap, snapshot_bytes=path.stat().st_size, attempt=cut["attempt"],
                 instance=new["owner"], timing=timing)
        phase = "finish"
        signal.alarm(60)
        subprocess.run([vmia, "exec", new["owner"], "/usr/bin/counter", "--finish"],
                       env=env, check=True, timeout=15)
        for line in current.stdout:
            if line == b"DONE\n":
                break
            read_tick(line)
        else:
            raise RuntimeError("missing final readback")
        require(not current.stdout.read(), "output after DONE")
        consume(current)
        auth.check(2 * rounds, "finished")
        require(auth.db.execute("SELECT count(*) FROM retired").fetchone()[0] == 2 * rounds, "wrong exit count")
        emit(result="PASS", rounds=rounds, transfers=len(gaps), ticks=tick,
             p50_ms=sorted(gaps)[(len(gaps)-1)//2], p95_ms=sorted(gaps)[(95*len(gaps)-1)//100], max_ms=max(gaps))
    except BaseException:
        signal.alarm(0)
        emit(result="FAIL", leg=revision+1, phase=phase, tick=tick, head=auth.head() if auth else None,
             receipt=receipt() if auth else None)
        for proc, log in processes.items():
            emit(process=log.name, status=proc.poll(), diagnostics=log.read_text(errors="replace")[-2048:])
        # Darwin workers have separate process groups. Ask the named
        # supervisor to reap them before falling back to process-group cleanup.
        if auth:
            with contextlib.suppress(OSError, subprocess.TimeoutExpired):
                head = auth.head()
                if not (remote and head["endpoint"]):
                    registry = root / ("peer" if head["endpoint"] else "home")
                    subprocess.run([vmia, "stop", head["owner"]], env=dict(env, VMIA_HOME=str(registry)),
                                   capture_output=True, timeout=5)
        raise
    finally:
        signal.alarm(0)
        for proc in processes:
            if proc.poll() is None:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
            proc.stdout.close()
        if auth:
            auth.db.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vmia", type=Path)
    parser.add_argument("pack", type=Path)
    parser.add_argument("--rounds", type=int, default=100)
    parser.add_argument("--cpu")
    parser.add_argument("--remote", action="store_true")
    parser.add_argument("--listener")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("rounds must be positive")
    signal.signal(signal.SIGALRM, timeout)
    with tempfile.TemporaryDirectory(dir="/tmp") as work:
        exercise(Path(work).resolve(), args.vmia.resolve(), args.pack.resolve(), args.rounds, args.remote, args.cpu, args.listener)
