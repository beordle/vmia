#!/usr/bin/env python3
"""Exercise live VirGL removal and reattachment in one macOS VMIA session."""

import argparse
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time

from qt_quick_gpu import tree, wait_for_log


GUEST = """
ulimit -c 0
trap '' PIPE
export QSG_INFO=1
qt=/usr/lib/qt6/bin/qmlscene
"$qt" /root/Benchmark.qml
echo "vmia-hotplug-old-exit $?"
while [ ! -f /root/renderer-reattached ]; do sleep 0.1; done
echo vmia-hotplug-new-start
exec "$qt" /root/Verify.qml
"""

VERIFY = """import QtQuick

Benchmark {
    property int swaps: 0
    onFrameSwapped: {
        if (++swaps === 90)
            Qt.callLater(function() { Qt.quit() })
    }
}
"""


def control(channel, command, expected):
    channel.send(command.encode("ascii"))
    reply = channel.recv(96).decode("ascii")
    valid = reply.startswith("error ") if expected == "error " else reply == expected
    if not valid:
        raise RuntimeError(f"GPU {command} returned {reply!r}, expected {expected!r}")


def frame_count(log, tag):
    return sum(line.startswith(tag + " ") for line in log.splitlines())


def wait_for_frames(process, path, tag, start_marker=None):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        log = path.read_text(errors="replace")
        if start_marker:
            _, _, log = log.partition(start_marker)
        if frame_count(log, tag) >= 5:
            return log
        time.sleep(0.035)
    raise RuntimeError(f"Missing {tag} animation frames. See {path}")


def renderer_pid(processes, contents):
    renderer = contents / "Helpers/virgl_test_server"
    return next((pid for pid, command in processes.items() if command.startswith(f"{renderer} ")), None)


def check_closed(connection):
    try:
        if connection.recv(1) == b"":
            return
    except ConnectionResetError:
        return
    raise RuntimeError("An old VirGL connection still returned data")


def check_bundled_launch(processes, contents, state):
    broker = contents / "Helpers/elfrun"
    rootfs = contents / "Resources/Alpine"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
    if not any(command.startswith(f"{broker} instance --rootfs {rootfs} ") for command in processes.values()):
        raise RuntimeError("The original bundled rootfs is not in use")
    if not any(command.startswith(f"{worker} ") for command in processes.values()):
        raise RuntimeError("The original bundled worker is not in use")
    if (state / "desktop/rootfs").exists() or list((state / "runtimes").iterdir()):
        raise RuntimeError("Startup materialized another rootfs or runtime")


def run(contents, output, direct):
    vmia = contents / "MacOS/vmia"
    tag = "vmia-iosurface-frame" if direct else "vmia-frame"
    mode = "--gpu-direct" if direct else "--gpu"
    log = output / (mode[2:] + ".log")
    with tempfile.TemporaryDirectory(prefix="vmia-gpu-hotplug-") as temporary:
        state = Path(temporary).resolve()
        home = state / "desktop/home"
        home.mkdir(parents=True)
        (home / "Benchmark.qml").write_bytes(Path(__file__).with_name("qt_quick_gpu.qml").read_bytes())
        (home / "Verify.qml").write_text(VERIFY)
        channel, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        with channel, child, socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as old_connection:
            channel.settimeout(10)
            command = [vmia, "shell", mode, "--gpu-control-fd", str(child.fileno()), "/bin/sh", "-c", GUEST]
            with log.open("wb") as stream:
                process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=stream, stderr=stream,
                                           pass_fds=(child.fileno(),), start_new_session=True,
                                           env=dict(os.environ, VMIA_HOME=str(state), VMIA_FRAME_TRACE="1"))
            child.close()
            try:
                before = wait_for_frames(process, log, tag)
                initial_tree = tree(process.pid)
                check_bundled_launch(initial_tree, contents, state)
                old_pid = renderer_pid(initial_tree, contents)
                if old_pid is None or "RENDERER: virgl" not in before or "ANGLE Metal Renderer: Apple" not in before:
                    raise RuntimeError(f"The first Qt scene did not use VirGL and Metal. See {log}")
                listener = Path(initial_tree[old_pid].rsplit(" --socket-path ", 1)[1]).with_suffix("")
                old_connection.settimeout(5)
                old_connection.connect(str(listener))
                control(channel, "status", "ok attached 1")
                control(channel, "attach", "error ")
                control(channel, "detach", "ok absent 1")
                check_closed(old_connection)
                old_exit = int(wait_for_log(process, log, "vmia-hotplug-old-exit ", timeout=20))
                removal_log = log.read_text(errors="replace")[len(before):]
                if not old_exit or not any(marker in removal_log for marker in (
                        "lost connection to rendering server", "Unable to get a valid fd")):
                    raise RuntimeError(f"The old Qt client did not report device loss. See {log}")
                if listener.exists() or renderer_pid(tree(process.pid), contents) is not None:
                    raise RuntimeError(f"The old renderer is still published. See {log}")
                control(channel, "detach", "error ")
                control(channel, "status", "ok absent 1")
                control(channel, "attach", "ok attached 2")
                check_closed(old_connection)
                (home / "renderer-reattached").touch()
                after = wait_for_frames(process, log, tag, "vmia-hotplug-new-start")
                new_tree = tree(process.pid)
                new_pid = renderer_pid(new_tree, contents)
                if (new_pid is None or new_pid == old_pid or "RENDERER: virgl" not in after or
                        "ANGLE Metal Renderer: Apple" not in after):
                    raise RuntimeError(f"The second Qt scene did not use the new VirGL renderer. See {log}")
                broker = contents / "Helpers/elfrun"
                if not any(command.startswith(f"{broker} instance ") and new_tree.get(pid) == command
                           for pid, command in initial_tree.items()):
                    raise RuntimeError("Reattachment restarted the VMIA instance")
                check_bundled_launch(new_tree, contents, state)
                if process.wait(timeout=24):
                    raise RuntimeError(f"The second Qt scene failed. See {log}")
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    process.wait(timeout=8)

    old_log, new_log = log.read_text(errors="replace").split("vmia-hotplug-new-start", 1)
    other_tag = "vmia-frame" if direct else "vmia-iosurface-frame"
    if frame_count(old_log + new_log, other_tag):
        raise RuntimeError(f"The scene used a different presentation path. See {log}")
    result = {"old_generation": 1, "new_generation": 2, "old_renderer_pid": old_pid,
              "new_renderer_pid": new_pid, "old_qt_exit_status": old_exit,
              "old_connection_closed_after_reattach": True,
              "old_frames": frame_count(old_log, tag), "new_frames": frame_count(new_log, tag), "frame_path": tag}
    log.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{mode}: old device lost ({old_exit}), renderer {old_pid} → {new_pid}, "
          f"{result['new_frames']} frames after reattach", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--direct", action="store_true")
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=True)
    run(options.app.resolve() / "Contents", options.output, options.direct)


if __name__ == "__main__":
    main()
