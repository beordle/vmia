#!/usr/bin/env python3
"""Verify a live Cocoa Wayland connection survives an Apple Silicon worker restart."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

from qt_quick_gpu import tree, wait_for_log


@contextmanager
def running(command, **options):
    with subprocess.Popen(command, start_new_session=True, **options) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)


def control_socket(desktop, launcher):
    deadline = time.monotonic() + 20
    prefix = f"{launcher} instance "
    while desktop.poll() is None and time.monotonic() < deadline:
        for command in tree(desktop.pid).values():
            if command.startswith(prefix):
                path = Path(command.rsplit(" ", 1)[1])
                if path.is_socket():
                    return path
        time.sleep(0.025)
    raise RuntimeError("Desktop instance broker did not start")


@contextmanager
def desktop_instance(command, launcher, **options):
    with running(command, **options) as process:
        control = control_socket(process, launcher)
        try:
            yield process, control
        finally:
            if process.poll() is None and control.is_socket():
                try:
                    subprocess.run([launcher, "instance-stop", control], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, timeout=8)
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    pass


def check(contents, fixture, output, discarded_snapshots):
    launcher = contents / "Helpers/elfrun"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
    desktop = contents / "MacOS/vmia"
    guest = "/root/wayland-checkpoint"
    source_trace = output / "wayland-checkpoint-source.log"
    with tempfile.TemporaryDirectory(prefix="vmia-wayland-checkpoint-") as temporary:
        state = Path(temporary)
        home = state / "desktop/home"
        home.mkdir(parents=True)
        shutil.copy2(fixture, home / "wayland-checkpoint")
        snapshot = state / "session.snap"
        with (output / "wayland-checkpoint-desktop.log").open("wb") as log, desktop_instance(
                [desktop, "shell", "--gui", "/bin/sleep", "120"], launcher,
                env=dict(os.environ, VMIA_HOME=str(state)), stdin=subprocess.DEVNULL,
                stdout=log, stderr=log) as (host, control):
            def capture(image, trace):
                options = ["--session", "--instance", control, image, "--", guest]
                with trace.open("wb") as log, running([launcher, "checkpoint", *options], stdin=subprocess.PIPE,
                                                      stdout=log, stderr=log) as source:
                    wait_for_log(source, trace, "wayland checkpoint ready")
                    workers = {pid for pid, command in tree(host.pid).items() if command == f"{worker} {guest}"}
                    assert len(workers) == 1, workers
                    source.send_signal(signal.SIGUSR2)
                    assert source.wait(timeout=20) == 0, trace.read_bytes()
                    assert image.is_file() and workers.isdisjoint(tree(host.pid)), workers
                return options

            options = capture(snapshot, source_trace)
            for index in range(discarded_snapshots):
                discarded = state / f"discarded-{index + 1}.snap"
                capture(discarded, output / "wayland-discarded-source.log")
                discarded.unlink()
            restored = subprocess.run([launcher, "restore", *options], input=b"X",
                                      capture_output=True, timeout=20)
            assert (restored.returncode, restored.stdout, restored.stderr) == (
                0, b"wayland queued event and new roundtrip verified\n", b""
            ), restored
            replay = subprocess.run([launcher, "restore", *options], input=b"X",
                                    capture_output=True, timeout=20)
            assert replay.returncode == 125 and not replay.stdout and b"Stale" in replay.stderr, replay
    print("Wayland checkpoint preserved the queued event and a new round trip; replay was refused")
    if discarded_snapshots:
        print(f"Discarded {discarded_snapshots} snapshots in the same broker while keeping another restorable")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--discarded-snapshots", type=int, default=0,
                        help="Capture and unlink this many snapshots before testing the kept image")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    check(args.app.resolve() / "Contents", args.fixture.resolve(), args.output, args.discarded_snapshots)
