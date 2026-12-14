#!/usr/bin/env python3
"""A running guest carried between hosts (refactor/11-snapshot.md, "跨主机迁移").

The counter guest (tests/matrix/counter.c, /usr/bin/counter in a rootfs pack: 12 ticks a quarter of a
second apart, then DONE) is frozen by one host at its second tick and goes on in another from the
next. A host is a native vmia (Linux, Windows: the same commands) or vmia.wasm in Node
(tests/migrate/wasm_host.mjs). Each host runs this on its own machine: the snapshots go between
them as files.

    across.py freeze  HOST RUNNER PACK DIR [--no-cpu-report]       writes DIR/HOST.snap and DIR/HOST.before
    across.py restore HOST RUNNER PACK DIR FROM [--no-cpu-report]  restores DIR/FROM.snap; checks it went on
                                                                  from FROM.before

HOST is linux, windows, wasm or wasm-v3; RUNNER the vmia executable, or vmia.wasm for wasm and wasm-v3
(with node on PATH or NODE). Every guest is shown its host's default CPU baseline, no --cpu: the
native workers' is the best named one the machine has (x86-64-v3-crypto on most), vmia.wasm's
x86-64-v2, and wasm-v3 is vmia.wasm with --cpu x86-64-v3-crypto; vmia.wasm executes all of
x86-64-v3-crypto, so it restores the native defaults' snapshots (refactor/34-wasm.md section 5.4).
The guest goes on when its first tick after the restore is the one after its last before,
it reaches tick 12 and DONE, and the restore exits 0. It must also see the CPU it started on: the
counter writes what it is shown on stderr (a "cpu" line: CPUID's vendor, family, model and
stepping, the feature bits of leaves 1, 7 and 0x80000001, /proc/cpuinfo's vendor_id) before its
first tick and after its last, and the two must be the same line, whichever vendor's machine each
host is (the Linux runner's is an AMD EPYC, vmia.wasm shows GenuineIntel). Its stdout is ticks and
DONE alone. HOST.before keeps the stdout up to the freeze, then the first "cpu" line. A program that
reports no CPU (tests/migrate/vector_counter.c) is moved with --no-cpu-report, on both steps. Prints one line per migration; exits
1 when one fails, with what each side printed.
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
FREEZE_TICK = 2  # as tests/migrate/wasm_host.mjs's
LAST_TICK = 12


def node():
    found = os.environ.get("NODE") or shutil.which("node")
    if not found:
        sys.exit("across: no node for the wasm host (NODE)")
    return found


def fail(what, **outputs):
    print(f"across: {what}")
    for name, text in outputs.items():
        for line in (text or "").splitlines()[-20:]:
            print(f"    {name}: {line}")
    sys.exit(1)


def wait_for(path, pattern, process, seconds):
    """Waits until the file holds a line matching PATTERN, or the process ends, or SECONDS pass."""
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if path.exists() and re.search(pattern, path.read_text(errors="replace"), re.M):
            return True
        if process.poll() is not None:
            return False
        time.sleep(0.05)
    return False


def freeze_native(runner, pack, home, snap):
    """Runs the counter under a native vmia, named, and has vmia snapshot --exit it at FREEZE_TICK."""
    env = dict(os.environ, VMIA_HOME=str(home))
    name = "across"
    out_path, err_path = home / "run.out", home / "run.err"
    with open(out_path, "wb") as out, open(err_path, "wb") as err:
        guest = subprocess.Popen([runner, "run", "--name", name, "--root", str(pack),
                                  "/usr/bin/counter"], stdin=subprocess.DEVNULL, stdout=out, stderr=err, env=env)
        try:
            if not wait_for(out_path, rf"^tick {FREEZE_TICK}$", guest, 60):
                guest.kill()
                fail("the guest did not reach its tick", stdout=out_path.read_text(errors="replace"),
                     stderr=err_path.read_text(errors="replace"))
            snapshot = subprocess.run([runner, "snapshot", "--exit", name, str(snap)], stdin=subprocess.DEVNULL,
                                      capture_output=True, text=True, env=env, timeout=120)
            status = guest.wait(timeout=120)
        finally:
            if guest.poll() is None:
                guest.kill()
    before = out_path.read_text(errors="replace")
    errors = err_path.read_text(errors="replace")
    if snapshot.returncode or status or not snap.exists():
        fail(f"no snapshot (vmia snapshot {snapshot.returncode}, the guest {status})", stdout=before,
             stderr=errors, snapshot=snapshot.stdout + snapshot.stderr)
    return before + "".join(line + "\n" for line in cpu_lines(errors)[:1])


def restore_native(runner, pack, home, snap):
    env = dict(os.environ, VMIA_HOME=str(home))
    done = subprocess.run([runner, "restore", "--root", str(pack), str(snap)], stdin=subprocess.DEVNULL,
                          capture_output=True, text=True, env=env, timeout=300)
    return done.returncode, done.stdout, done.stderr


def ticks(text):
    return [int(n) for n in re.findall(r"^tick (\d+)$", text, re.M)]


def cpu_lines(text):
    return re.findall(r"^cpu .*$", text, re.M)


def main(argv):
    cpu_report = "--no-cpu-report" not in argv
    argv = [a for a in argv if a != "--no-cpu-report"]
    if len(argv) < 5 or argv[0] not in ("freeze", "restore") or argv[1] not in ("linux", "windows", "wasm", "wasm-v3") or \
            (argv[0] == "restore") != (len(argv) == 6):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    command, host, runner, pack, directory = argv[:5]
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    pack = Path(pack).resolve()
    with tempfile.TemporaryDirectory(prefix="vmia-across-") as scratch:
        home = Path(scratch)
        if command == "freeze":
            snap, before_path = directory / f"{host}.snap", directory / f"{host}.before"
            if host.startswith("wasm"):
                cpu = ["x86-64-v3-crypto"] if host == "wasm-v3" else []
                done = subprocess.run([node(), str(HERE / "wasm_host.mjs"), "freeze", runner, str(pack), str(snap),
                                       str(before_path), *cpu], capture_output=True, text=True, timeout=600)
                if done.returncode:
                    fail("the wasm host did not freeze the guest", stdout=done.stdout, stderr=done.stderr)
            else:
                before_path.write_text(freeze_native(runner, pack, home, snap))
            before = before_path.read_text(errors="replace")
            shown = cpu_lines(before)
            if cpu_report and len(shown) != 1:
                fail(f"{host}: the guest did not say what CPU it is shown", before=before)
            print(f"{host}: frozen at tick {ticks(before)[-1]} ({snap.stat().st_size} bytes)" +
                  (f", shown {shown[0]}" if cpu_report else ""))
            return 0
        origin = argv[5]
        snap = directory / f"{origin}.snap"
        before = (directory / f"{origin}.before").read_text(errors="replace")
        if host.startswith("wasm"):
            done = subprocess.run([node(), str(HERE / "wasm_host.mjs"), "restore", runner, str(pack), str(snap)],
                                  capture_output=True, text=True, timeout=600)
            status, after, errors = done.returncode, done.stdout, done.stderr
        else:
            status, after, errors = restore_native(runner, pack, home, snap)
    label = f"{origin} -> {host}"
    last, resumed = ticks(before), ticks(after)
    if status:
        fail(f"{label}: the restore exited {status}", before=before, after=after, stderr=errors)
    if not last or not resumed or resumed[0] != last[-1] + 1:
        fail(f"{label}: tick {resumed[0] if resumed else 'none'} after tick {last[-1] if last else 'none'}",
             before=before, after=after, stderr=errors)
    if resumed[-1] != LAST_TICK or not re.search(r"^DONE$", after, re.M):
        fail(f"{label}: the guest did not finish", before=before, after=after, stderr=errors)
    if not cpu_report:
        print(f"{label}: ok (frozen at tick {last[-1]}, went on from tick {resumed[0]} to DONE)")
        return 0
    # The CPU it was shown when it started (on the freezing host), and after its last tick here (on
    # stderr, with what vmia itself says there).
    started, ended = cpu_lines(before), cpu_lines(errors)
    if len(started) != 1 or len(ended) != 1 or started != ended:
        fail(f"{label}: the guest did not see the CPU it started on", before=before, after=after, stderr=errors)
    print(f"{label}: ok (frozen at tick {last[-1]}, went on from tick {resumed[0]} to DONE; "
          f"{' '.join(started[0].split()[1:3])} kept)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
