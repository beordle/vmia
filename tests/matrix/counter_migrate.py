#!/usr/bin/env python3
"""Check that the counter really continued across a checkpoint."""

import argparse
import hashlib
import os
import platform
import select
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def counter_lines(path):
    return [line for line in path.read_text().splitlines() if line.startswith("tick ") or line == "DONE"]


def check_ticks(label, before, after):
    pre, post = counter_lines(before), counter_lines(after)
    expected = [f"tick {tick}" for tick in range(1, 13)] + ["DONE"]
    if not pre or not post or pre[-1] == "DONE" or pre + post != expected:
        raise RuntimeError(f"{label}: counter did not continue: before={pre}, after={post}")
    print(f"{label}: {pre[-1]} -> {post[0]} ... DONE", flush=True)


def check_mounts(vmia, snapshot, work):
    # A private target with no executable. Inspection must only need the mount root.
    target, state = work / "target-root", work / "unused-home"
    target.mkdir()
    exe = target / "usr/bin/counter"

    def expect(message, *options):
        result = subprocess.run([vmia, "preflight", *options, snapshot], text=True,
                                env=dict(os.environ, VMIA_HOME=str(state)), capture_output=True, timeout=10)
        if (result.returncode != 1 or message not in result.stdout or "tick " in result.stdout
                or "exe /usr/bin/counter" not in result.stdout or state.exists()):
            raise RuntimeError(f"unexpected mount preflight: {result}")

    expect("BLOCKED missing target binding")
    expect("UNVERIFIED no pinned content version", "--root", target)
    expect("BLOCKED target mode", "--root", f"{target}:ro")
    exe.parent.mkdir(parents=True)
    exe.write_bytes(b"first")
    before = exe.stat()
    exe.write_bytes(b"other")
    assert exe.stat().st_ino == before.st_ino and exe.stat().st_size == before.st_size
    expect("UNVERIFIED no pinned content version", "--root", target)
    replaced = exe.with_suffix(".new")
    replaced.write_bytes(b"third")
    replaced.replace(exe)
    assert exe.stat().st_ino != before.st_ino
    expect("UNVERIFIED no pinned content version", "--root", target)
    assert exe.read_bytes() == b"third" and list(target.iterdir()) == [target / "usr"]
    print("Mount preflight rejected missing, changed and replaced directory content", flush=True)


def check_handoff(vmia, rootfs, snapshot, work, env, engine, before, after, command):
    changed = work / "changed.pack"
    data = bytearray(Path(rootfs).read_bytes())
    data[-1] ^= 1
    changed.write_bytes(data)
    pinned = b"PINNED " + hashlib.sha256(Path(rootfs).read_bytes()).hexdigest().encode() + b"\n"
    # A prepared receiver must use the same private pack after the source cut,
    # even if another file replaces the path while the source is still writing.
    if os.name == "posix":
        target = work / "prepared.pack"
        future = work / "future.snap"
        shutil.copyfile(rootfs, target)
        with subprocess.Popen([vmia, "restore", "--handoff", "--standby", "-", "--engine", engine,
                               "--root", target, future], env=env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as receiver:
            try:
                if not select.select([receiver.stdout], [], [], 15)[0] or receiver.stdout.readline(80) != pinned:
                    raise RuntimeError("receiver did not pin the pack before the snapshot existed")
                target.unlink()
                shutil.copyfile(changed, target)
                shutil.copyfile(snapshot, future)
                out, err = receiver.communicate(hashlib.sha256(snapshot.read_bytes()).hexdigest().encode(), timeout=20)
                if not receiver.returncode or out != b"READY\n":
                    raise RuntimeError(f"receiver reopened a replaced path or ran without G: {out!r} {err!r}")
            finally:
                if receiver.poll() is None:
                    receiver.kill()
    for mode in ("--eager", "--lazy"):
        args = [vmia, "restore", "--handoff", mode, "--engine", engine]
        for root, why in ((changed, "full SHA-256"), (f"{rootfs}:ro", "mount mode")):
            result = subprocess.run([*args, "--root", root, snapshot], env=env, text=True,
                                    capture_output=True, timeout=10)
            if result.returncode == 0 or why not in result.stderr or "tick " in result.stdout:
                raise RuntimeError(f"unexpected handoff: {result}")
        case = ["--name", "target", "--root", rootfs, snapshot]
        wrong = subprocess.run([*args, "--standby", "0" * 64, *case], env=env, input=b"G",
                               capture_output=True, timeout=10)
        if not wrong.returncode or wrong.stdout or b"snapshot SHA-256" not in wrong.stderr:
            raise RuntimeError(f"accepted wrong snapshot: {wrong}")
        # A truncated digest, early grant or mismatched snapshot must never reach READY.
        for reply in (b"", b"G", b"0" * 64):
            refused = subprocess.run([*args, "--standby", "-", *case], env=env, input=reply,
                                     capture_output=True, timeout=10)
            if not refused.returncode or refused.stdout != pinned:
                raise RuntimeError(f"bad deferred digest accepted: {refused}")
        gate = [*args, "--standby", hashlib.sha256(snapshot.read_bytes()).hexdigest(), *case]
        denied = subprocess.run(gate, env=env, input=b"", capture_output=True, timeout=20)
        if not denied.returncode or denied.stdout.splitlines() != [b"READY"]:
            raise RuntimeError(f"standby ran without a grant: {denied}")
        run = subprocess.run(gate, env=env, input=b"G", capture_output=True, timeout=30)
        if run.returncode or not run.stdout.startswith(b"READY\n"):
            raise RuntimeError(f"standby failed: {run}")
        after.write_bytes(run.stdout)
        check_ticks(f"pinned pack {mode}", before, after)


def run_local(vmia, rootfs, source, target, handoff=False, fork=False, export=None):
    host = platform.system().replace("Darwin", "macOS")
    label = f"{host} {source} -> {target}"
    with tempfile.TemporaryDirectory(prefix="vmia-mig.", dir="/tmp") as tmp:
        work = Path(tmp)
        env = dict(os.environ, VMIA_HOME=tmp)
        before, after = work / "before.log", work / "after.log"
        snapshot, save_log = work / "counter.snap", work / "snapshot.log"

        def command(args, log):
            with log.open("w") as output:
                subprocess.run([vmia, *args], env=env, stdin=subprocess.DEVNULL,
                               stdout=output, stderr=subprocess.STDOUT, check=True, timeout=30)

        source_root = rootfs
        if handoff:
            source_root = work / "source.pack"
            source_root.write_bytes(Path(rootfs).read_bytes())
        with before.open("w") as output:
            flags = ["--handoff"] if handoff else []
            if export:
                flags += ["--cpu", "x86-64-v2"]
            guest = subprocess.Popen([vmia, "run", *flags, "--name", "source", "--engine", source,
                                      "--root", source_root, "/usr/bin/counter", *(["--fork"] if fork else [])], env=env,
                                     stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 10
            while "tick 1" not in counter_lines(before):
                if guest.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"{label}: source did not reach tick 1")
                time.sleep(0.02)
            if handoff:
                # Even an in-place write before the first snapshot must leave the running image intact.
                with source_root.open("r+b") as pack:
                    pack.seek(-1, os.SEEK_END)
                    changed = pack.read(1)[0] ^ 1
                    pack.seek(-1, os.SEEK_END)
                    pack.write(bytes([changed]))
            if handoff:
                saved = subprocess.run([vmia, "snapshot", "--hold", "source", snapshot], env=env,
                                       input=b"C", capture_output=True, timeout=30)
                if saved.returncode or saved.stdout != b"FROZEN\n":
                    raise RuntimeError(f"hold failed: {saved}")
            else:
                command(["snapshot", "--exit", "source", snapshot], save_log)
            if guest.wait(timeout=10) != 0:
                raise RuntimeError(f"{label}: source exited with status {guest.returncode}")
            if handoff:
                if fork:
                    report = subprocess.check_output([vmia, "preflight", "--root", rootfs, snapshot],
                                                     env=env, text=True, timeout=10)
                    if "2 process(es)" not in report:
                        raise RuntimeError(f"expected a two-member session: {report}")
                if export:
                    shutil.copyfile(snapshot, export.with_suffix(".snap"))
                    export.with_suffix(".ticks").write_text("\n".join(counter_lines(before)) + "\n")
                    return
                check_handoff(vmia, rootfs, snapshot, work, env, target, before, after, command)
                return
            if Path(rootfs).is_dir():
                check_mounts(vmia, snapshot, work)
            command(["restore", "--name", "target", "--engine", target, "--root", rootfs, snapshot], after)
            check_ticks(label, before, after)
        except (OSError, RuntimeError, subprocess.SubprocessError):
            for log in (before, save_log, after):
                if log.exists():
                    print(f"{log.name}:\n{log.read_text(errors='replace')}", file=sys.stderr, end="")
            for name in ("source", "target"):
                try:
                    subprocess.run([vmia, "stop", name], env=env, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=3)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            raise
        finally:
            if guest.poll() is None:
                guest.kill()
                guest.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    check = actions.add_parser("check")
    check.add_argument("label")
    check.add_argument("before", type=Path)
    check.add_argument("after", type=Path)
    local = actions.add_parser("local", aliases=["darwin"])
    local.add_argument("--export", type=Path, help="stage the x86-64 handoff for a second host")
    local.add_argument("--fork", action="store_true")
    local.add_argument("--handoff", action="store_true")
    local.add_argument("vmia")
    local.add_argument("rootfs")
    local.add_argument("source", choices=("shadow", "hv"))
    local.add_argument("target", choices=("shadow", "hv"))
    args = parser.parse_args()
    try:
        if args.action == "check":
            check_ticks(args.label, args.before, args.after)
        else:
            if args.export and not args.handoff:
                parser.error("--export requires --handoff")
            run_local(args.vmia, args.rootfs, args.source, args.target, args.handoff, args.fork, args.export)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
