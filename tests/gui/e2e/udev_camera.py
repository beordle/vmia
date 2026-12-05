#!/usr/bin/env python3
"""Run the eudev camera fixture in two copies of the same signed VMIA.app."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time

from qt_quick_gpu import tree, wait_for_log


def wait_for_window(tool, process, title):
    for _ in range(100):
        result = subprocess.run([tool, str(process.pid), title], text=True, capture_output=True)
        if result.returncode == 0:
            print(result.stdout.strip(), flush=True)
            return
        time.sleep(0.05)
    raise RuntimeError(f"Missing Cocoa window {title}")


def stop(process):
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.wait(timeout=4)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()


def launch(bundle, fixture, state, label, resources):
    log = state / "guest.log"
    config = state / "state"
    home = config / "desktop/home"
    home.mkdir(parents=True)
    shutil.copy2(fixture, home / "camera-probe")
    contents = bundle / "Contents"
    elfrun = contents / "Helpers/elfrun"
    rootfs = contents / "Resources/Alpine"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
    with log.open("w") as stream:
        process = subprocess.Popen([contents / "MacOS/vmia", "shell", "--gui", "/root/camera-probe", label],
                                   env=dict(os.environ, VMIA_HOME=str(config)), stdin=subprocess.DEVNULL,
                                   stdout=stream, stderr=stream, start_new_session=True)
    resources.callback(stop, process)
    wait_for_log(process, log, "camera: udev monitor ready")
    children = tree(process.pid).values()
    prefix = f"{elfrun} instance --rootfs {rootfs} "
    control = next((child.split()[-1] for child in children if child.startswith(prefix)), None)
    if not control or not any(child.startswith(f"{worker} ") for child in children):
        raise RuntimeError(f"{label} did not use its bundled rootfs and worker")
    if (config / "desktop/rootfs").exists() or list((config / "runtimes").iterdir()):
        raise RuntimeError(f"{label} materialized another rootfs or worker")
    if (rootfs / "usr/libexec/vmia-audio-service").is_file():
        audio = Path(control).parent / "tmp/.vmia-audio"
        for _ in range(100):
            if (audio / "ready").is_file() and all((audio / end).is_fifo() for end in ("input", "output")):
                break
            time.sleep(0.05)
        else:
            raise RuntimeError(f"{label} did not expose the guest's PulseAudio FIFOs to the host")
        subprocess.run([elfrun, "run", "--instance", control, "/usr/bin/pactl", "info"],
                       check=True, capture_output=True, timeout=10)
    print(f"{label} using bundled worker and rootfs via {control}", flush=True)
    return process, log, control, home


def exercise(elfrun, instance, label, window_probe):
    process, log, control, _ = instance
    for action, event, title in (
        ("attach", "udev add, read frames", "streaming"),
        ("detach", "udev remove, old fd returns ENODEV", "detached"),
        ("attach", "udev add, reopened and read frames, old fd stays invalid", "replugged"),
    ):
        subprocess.run([elfrun, "instance-camera", control, action], check=True, timeout=10)
        wait_for_log(process, log, f"camera: {event}", timeout=15)
        if window_probe:
            wait_for_window(window_probe, process, f"{label} {title}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("fixture", type=Path, help="Alpine ARM64 build of udev_camera_qt.cpp")
    parser.add_argument("output", type=Path, help="new output directory")
    parser.add_argument("--window-probe", type=Path, help="optional Core Graphics window title probe")
    args = parser.parse_args()
    bundle, output = args.bundle.resolve(), args.output.resolve()
    output.mkdir(parents=True)
    elfrun = bundle / "Contents/Helpers/elfrun"
    subprocess.run(["codesign", "--verify", "--deep", "--strict", bundle], check=True)
    with ExitStack() as resources:
        a = launch(bundle, args.fixture, output / "a", "Camera A", resources)
        b = launch(bundle, args.fixture, output / "b", "Camera B", resources)
        if a[2] == b[2]:
            raise RuntimeError("Desktop sessions share an instance control socket")
        exercise(elfrun, a, "Camera A", args.window_probe)
        subprocess.run([elfrun, "run", "--instance", b[2], "/bin/sh", "-c",
                        "test -S /run/udev/control && test ! -e /dev/video0 && test ! -e /run/udev/data/c81:0"],
                       check=True, timeout=10)
        if "camera: udev add," in b[1].read_text():
            raise RuntimeError("Camera A events reached instance B")
        print("Camera B saw neither the device, its udev database entry, nor its events", flush=True)
        exercise(elfrun, b, "Camera B", args.window_probe)
        for process, _, control, home in (a, b):
            (home / ".vmia-camera-probe-finish").touch()
            if process.wait(timeout=10) or Path(control).exists():
                raise RuntimeError("Desktop, its instance, or eudevd did not exit cleanly")
    print("PASS: eudev hotplug and recovery in two isolated desktop sessions", flush=True)


if __name__ == "__main__":
    main()
