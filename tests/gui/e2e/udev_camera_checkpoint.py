#!/usr/bin/env python3
"""Check cold restore and failed snapshot publication with a simulated camera."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time

from qt_quick_gpu import tree, wait_for_log
from udev_camera import stop


TITLE = "Camera cold snapshot"


def launch(contents, state, log, mode, image, arguments, resources):
    app = contents / "MacOS/vmia"
    elfrun = contents / "Helpers/elfrun"
    rootfs = contents / "Resources/Alpine"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
    with log.open("w") as stream:
        process = subprocess.Popen([app, "shell", f"--{mode}", image, *arguments], stdin=subprocess.DEVNULL,
                                   stdout=stream, stderr=stream, start_new_session=True,
                                   env=dict(os.environ, VMIA_HOME=str(state)))
    resources.callback(stop, process)
    prefix = f"{elfrun} instance --rootfs {rootfs} "
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        commands = tree(process.pid).values()
        control = next((command.split()[-1] for command in commands if command.startswith(prefix)), None)
        if control and any(command.startswith(f"{worker} ") for command in commands):
            if (state / "desktop/rootfs").exists() or list((state / "runtimes").iterdir()):
                raise RuntimeError("Desktop startup materialized a rootfs or worker")
            print(f"{mode}: signed bundle paths, VMIA PID {process.pid}", flush=True)
            return process, control
        time.sleep(0.035)
    raise RuntimeError(f"Desktop {mode} did not start. See {log}")


def window(tool, process, title):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        inspect = subprocess.run([tool, "inspect", str(process.pid), title], text=True, capture_output=True)
        if not inspect.returncode:
            print(inspect.stdout.strip(), flush=True)
            return
        time.sleep(0.05)
    raise RuntimeError(f"Missing Cocoa window {title}")


def click(tool, process, title):
    command = [tool, "click", str(process.pid), title, "0.5", "0.94"]
    for _ in range(4):
        result = subprocess.run(command, text=True, capture_output=True, timeout=10)
        if result.returncode == 0:
            return
        # The helper checks focus before posting input. A new Cocoa window may still be activating.
        if result.stderr.strip() != "VMIA did not activate":
            raise RuntimeError(result.stderr.strip())
    raise RuntimeError("VMIA did not activate for the camera test")


def camera(helper, control, action):
    subprocess.run([helper, "instance-camera", control, action], check=True, timeout=10)


def ready_without_camera(helper, control):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        status = subprocess.run([helper, "run", "--instance", control, "/bin/sh", "-c",
                                 "test -S /run/udev/control && test ! -e /dev/video0"], capture_output=True, timeout=5)
        if not status.returncode:
            return
        time.sleep(0.05)
    raise RuntimeError("The restored instance never had eudevd ready with the camera detached")


def check_click(tool, process, log, home, count, native_input):
    window(tool, process, f"{TITLE} detached")
    if native_input:
        click(tool, process, f"{TITLE} detached")
    else:
        # Exercise the saved Qt event loop and button handler without moving the host pointer.
        with (home / ".vmia-camera-probe-click").open("x"):
            pass
    wait_for_log(process, log, f"camera: click count {count}", timeout=5)


def save(source, control, image, source_log):
    old = set(tree(source.pid))
    source.send_signal(signal.SIGUSR2)
    if source.wait(timeout=25) or Path(control).exists():
        raise RuntimeError(f"The source didn't save and stop. See {source_log}")
    with image.open("rb") as stream:
        if stream.read(8) != b"VMIASNAP":
            raise RuntimeError("Desktop capture did not write a core snapshot")
    active = set(map(int, subprocess.check_output(["/bin/ps", "-ax", "-o", "pid="], text=True).split()))
    if old & active:
        raise RuntimeError(f"Source processes remained running: {old & active}")
    print(f"checkpoint: {image.stat().st_size} bytes and all source processes exited", flush=True)


def check(bundle, fixture, output, tool, mode, native_input):
    subprocess.run(["codesign", "--verify", "--deep", "--strict", bundle], check=True)
    contents = bundle / "Contents"
    helper = contents / "Helpers/elfrun"
    state = output / "state"
    home = state / "desktop/home"
    home.mkdir(parents=True)
    shutil.copy2(fixture, home / "camera-probe")
    image = output / "desktop.snap"
    source_log = output / "checkpoint.log"
    restore_log = output / "restore.log"
    with ExitStack() as resources:
        arguments = ["/root/camera-probe", TITLE]
        if not native_input:
            arguments.append("--test-input")
        source, control = launch(contents, state, source_log, "checkpoint", image,
                                 arguments, resources)
        wait_for_log(source, source_log, "camera: udev monitor ready")
        camera(helper, control, "attach")
        wait_for_log(source, source_log, "camera: udev add, read frames")
        source.send_signal(signal.SIGUSR2)
        wait_for_log(source, source_log, "vmia: detach the camera before saving the desktop", timeout=5)
        if image.exists():
            raise RuntimeError("An attached camera should prevent desktop capture")
        camera(helper, control, "detach")
        wait_for_log(source, source_log, "camera: udev remove, old fd returns ENODEV")
        clicks = 1
        check_click(tool, source, source_log, home, clicks, native_input)

        if mode in ("rollback", "both"):
            # Occupy the destination after startup to exercise publication itself.
            previous = b"previous checkpoint"
            with image.open("xb") as marker:
                marker.write(previous)
            source.send_signal(signal.SIGUSR2)
            wait_for_log(source, source_log, "publication was not confirmed, guest resumed", timeout=25)
            if source.poll() is not None or image.read_bytes() != previous:
                raise RuntimeError("A failed publication did not preserve both the original checkpoint and desktop")
            ready_without_camera(helper, control)
            clicks += 1
            check_click(tool, source, source_log, home, clicks, native_input)
            image.unlink()
            print("checkpoint collision: preserved the previous file and resumed the original Qt application", flush=True)

        save(source, control, image, source_log)
        if mode == "rollback":
            print("PASS: snapshot publication rolled back and a retry saved successfully", flush=True)
            return

        restored, control = launch(contents, state, restore_log, "restore", image, [], resources)
        ready_without_camera(helper, control)
        check_click(tool, restored, restore_log, home, clicks + 1, native_input)
        print("restore: the original Qt application advanced its in-memory counter with the camera detached", flush=True)
        camera(helper, control, "attach")
        wait_for_log(restored, restore_log, "camera: udev add, reopened and read frames, old fd stays invalid", timeout=15)
        window(tool, restored, f"{TITLE} replugged")
        if "camera: udev monitor ready" in restore_log.read_text():
            raise RuntimeError("Restore relaunched the Qt program instead of resuming its saved subscription")
        (home / ".vmia-camera-probe-finish").touch()
        if restored.wait(timeout=10) or Path(control).exists():
            raise RuntimeError(f"The restored desktop didn't exit cleanly. See {restore_log}")
    print("PASS: desktop cold restore, Qt state, restored udev subscription and new V4L2 frames", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("fixture", type=Path, help="Alpine ARM64 build of udev_camera_qt.cpp")
    parser.add_argument("output", type=Path)
    parser.add_argument("--desktop-tool", type=Path, required=True, help="compiled tests/gui/e2e/desktop.swift")
    parser.add_argument("--mode", choices=("checkpoint", "rollback", "both"), default="both")
    parser.add_argument("--native-input", action="store_true", help="send Cocoa mouse input instead of calling the Qt button")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    try:
        check(args.bundle.resolve(), args.fixture.resolve(), output, args.desktop_tool.resolve(),
              args.mode, args.native_input)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        for name in ("checkpoint.log", "restore.log"):
            path = output / name
            if path.is_file():
                with path.open("rb") as stream:
                    stream.seek(max(0, path.stat().st_size - 2048))
                    print(f"{name}:\n{stream.read().decode(errors='replace').strip()}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
