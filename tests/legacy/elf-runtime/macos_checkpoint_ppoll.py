#!/usr/bin/env python3
"""Verify a timed ppoll survives a worker replacement or failed publication."""

import argparse
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

from macos_session_checkpoint import running, until


def check(elfrun, fixture, state):
    name = "checkpoint-ppoll"
    shutil.copy2(fixture, state / name)
    expected = b"timed poll received input\n"
    for case in ("ready", "expire", "rollback"):
        snapshot = state / f"{case}.snapshot"
        if case == "rollback":
            snapshot.write_bytes(b"occupied")
        trace = state / f"{case}.log"
        args = ["--session", "--rootfs", state, snapshot, "--", f"/{name}"]
        with trace.open("wb") as log, running([elfrun, "checkpoint", *args, case], stdout=log, stderr=log) as source:
            until(lambda: b"timed poll ready" in trace.read_bytes(), "fixture did not enter ppoll")
            time.sleep(0.12)
            source.send_signal(signal.SIGUSR2)
            if case == "rollback":
                until(lambda: b"File exists" in trace.read_bytes(), "publication failure was not reported")
                source.communicate(b"X", timeout=6)
                output = trace.read_bytes()
                assert source.returncode == 125 and expected in output, output
                assert output.count(b"File exists") == 1 and b"Invalid argument" not in output, output
                assert snapshot.read_bytes() == b"occupied"
                continue
            assert source.wait(timeout=8) == 0, trace.read_bytes()
        with snapshot.open("rb") as image:
            assert image.read(12) == b"VMIADSES\x03\x00\x00\x00"
        restore = [elfrun, "restore", *args]
        if case == "ready":
            result = subprocess.run(restore, input=b"X", capture_output=True, timeout=8)
            assert (result.returncode, result.stdout, result.stderr) == (0, expected, b""), result
        else:
            time.sleep(3)
            with running(restore, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as worker:
                # Keep stdin open and empty so EOF cannot wake the poll.
                worker.wait(timeout=1.5)
                assert (worker.returncode, worker.stdout.read(), worker.stderr.read()) == (
                    0, b"timed poll expired\n", b""
                )
    print("macOS ppoll checkpoint: input, deadline while stopped and rollback passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elfrun", type=Path)
    parser.add_argument("fixture", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vmia-checkpoint-ppoll-") as temporary:
        check(args.elfrun.resolve(), args.fixture.resolve(), Path(temporary))
