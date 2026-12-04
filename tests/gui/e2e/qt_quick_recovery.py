#!/usr/bin/env python3
"""Verify planned VirGL removal keeps a live Qt Quick window and its state."""

import argparse
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import tempfile
import time

from qt_quick_gpu import tree, wait_for_log
from qt_quick_hotplug import check_bundled_launch, check_closed, control, renderer_pid, wait_for_frames


SCENE = """import QtQuick

Benchmark {
    id: scene
    autoFinish: false
    minimumWidth: 400
    maximumWidth: 1200
    property int initializations: 0
    property int swaps: 0
    property string preservedToken: Math.random().toString(36).substring(2)
    Text {
        anchors.left: parent.left
        anchors.top: parent.top
        z: 1
        color: "white"
        text: scene.preservedToken
    }
    onSceneGraphInitialized: {
        ++initializations
        console.log("vmia-scene-init", initializations, preservedToken)
    }
    onSceneGraphInvalidated: {
        if (initializations === 1)
            Qt.callLater(function() { pausedEvent.start() })
    }
    Timer {
        id: pausedEvent
        interval: 120
        onTriggered: {
            scene.width -= 16
            console.log("vmia handled a window change while paused")
        }
    }
    onFrameSwapped: {
        if (initializations === 2 && ++swaps === 60)
            Qt.callLater(function() { Qt.quit() })
    }
}
"""


def check(contents, output, direct, crash):
    option = "--gpu-direct" if direct else "--gpu"
    tag = "vmia-iosurface-frame" if direct else "vmia-frame"
    trace = output / (option[2:] + ("-crash.log" if crash else "-recovery.log"))
    with tempfile.TemporaryDirectory(prefix="vmia-qt-recovery-") as temporary:
        state = Path(temporary).resolve()
        home = state / "desktop/home"
        home.mkdir(parents=True)
        (home / "Benchmark.qml").write_bytes(Path(__file__).with_name("qt_quick_gpu.qml").read_bytes())
        (home / "Recovery.qml").write_text(SCENE)
        controller, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        with controller, child, socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as retired:
            controller.settimeout(12)
            command = [contents / "MacOS/vmia", "shell", option]
            if not crash:
                command.extend(["--gpu-control-fd", str(child.fileno())])
            command.extend(["/usr/lib/qt6/bin/qmlscene", "/root/Recovery.qml"])
            with trace.open("wb") as log:
                process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                           pass_fds=() if crash else (child.fileno(),), start_new_session=True,
                                           env=dict(os.environ, VMIA_HOME=str(state), VMIA_FRAME_TRACE="1",
                                                    VMIA_GPU_RECOVERY_TRACE="1"))
            child.close()
            try:
                wait_for_log(process, trace, "vmia Qt GPU recovery registered")
                before = wait_for_frames(process, trace, tag)
                previous = tree(process.pid)
                check_bundled_launch(previous, contents, state)
                old_renderer = renderer_pid(previous, contents)
                if old_renderer is None:
                    raise RuntimeError(f"No VirGL renderer. See {trace}")
                path = Path(previous[old_renderer].rsplit(" --socket-path ", 1)[1]).with_suffix("")
                retired.settimeout(5)
                retired.connect(str(path))
                if crash:
                    os.kill(old_renderer, signal.SIGKILL)
                else:
                    control(controller, "detach", "ok absent 1")
                wait_for_log(process, trace, "vmia Qt GPU paused")
                check_closed(retired)
                if not crash:
                    frozen = trace.read_text(errors="replace")
                    wait_for_log(process, trace, "vmia handled a window change while paused", timeout=10)
                    time.sleep(0.25)
                    if any(line.startswith(tag + " ") for line in
                           trace.read_text(errors="replace")[len(frozen):].splitlines()):
                        raise RuntimeError(f"Frames continued with the device detached. See {trace}")
                    control(controller, "attach", "ok attached 2")
                wait_for_log(process, trace, "vmia Qt GPU resumed 2")
                check_closed(retired)
                after = wait_for_frames(process, trace, tag, "vmia Qt GPU paused")
                current = tree(process.pid)
                check_bundled_launch(current, contents, state)
                new_renderer = renderer_pid(current, contents)
                worker_path = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
                old_workers = {pid for pid, entry in previous.items() if entry.startswith(f"{worker_path} ")}
                new_workers = {pid for pid, entry in current.items() if entry.startswith(f"{worker_path} ")}
                before_ids = set(re.findall(rf"^{tag} (\d+) ", before, re.M))
                after_ids = set(re.findall(rf"^{tag} (\d+) ", after, re.M))
                if (not new_renderer or old_renderer == new_renderer or old_workers != new_workers or
                        len(new_workers) != 1 or len(before_ids) != 1 or before_ids != after_ids):
                    raise RuntimeError(f"Expected a new GPU and the original Qt worker and window. See {trace}")
                if process.wait(timeout=30):
                    raise RuntimeError(f"Qt failed after rebuilding its scene graph. See {trace}")
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    process.wait(timeout=8)

    log = trace.read_text(errors="replace")
    if crash and "vmia virgl: rendering connection lost" not in log:
        raise RuntimeError(f"Mesa did not report the abrupt transport loss. See {trace}")
    initializations = re.findall(r"vmia-scene-init ([12]) (\S+)", log)
    if (len(initializations) != 2 or initializations[0][0] != "1" or initializations[1][0] != "2" or
            initializations[0][1] != initializations[1][1] or log.count("ANGLE Metal Renderer: Apple") < 2):
        raise RuntimeError(f"The Qt scene did not preserve state while rebuilding on Metal. See {trace}")
    frame_times = [int(value) for value in re.findall(rf"^{tag} \d+ (\d+)$", log, re.M)]
    result = {"qt_worker_pid": next(iter(new_workers)), "window": next(iter(after_ids)),
              "old_renderer_pid": old_renderer, "new_renderer_pid": new_renderer,
              "old_connection_closed_after_reattach": True, "scene_graph_initializations": 2,
              "qml_state_preserved": True, "frames": len(frame_times),
              "automatic_recovery": crash,
              "longest_frame_gap_ms": max(b - a for a, b in zip(frame_times, frame_times[1:])) / 1000}
    if not crash:
        result["window_event_during_removal"] = True
    trace.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{option}: Qt PID {result['qt_worker_pid']}, window {result['window']}, "
          f"scene state survived renderer {old_renderer} → {new_renderer}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--direct", action="store_true")
    parser.add_argument("--crash", action="store_true", help="Kill the renderer and wait for automatic recovery")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    check(args.app.resolve() / "Contents", args.output, args.direct, args.crash)
