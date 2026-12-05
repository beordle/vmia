#!/usr/bin/env python3
"""Measure keyboard response and GPU reattachment across a macOS Qt checkpoint."""

import argparse
import ctypes
import json
import mmap
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import tempfile
import time

from qt_quick_gpu import tree, wait_for_log
from qt_quick_hotplug import control, renderer_pid
from qt_quick_recovery import SCENE
from wayland_checkpoint import desktop_instance, running


QML = "/usr/lib/qt6/bin/qmlscene"
INPUT_PROBE = """
    property int inputCount: 0
    readonly property bool acceptsBenchmarkInput: active && inputTarget.activeFocus
    onAcceptsBenchmarkInputChanged: if (acceptsBenchmarkInput) console.log("vmia-wayland-input-ready")
    Item {
        id: inputTarget
        anchors.fill: parent
        focus: true
        Component.onCompleted: forceActiveFocus()
        Keys.onPressed: function(event) {
            if (event.key === Qt.Key_F7) {
                event.accepted = true
                if (scene.inputCount === 0)
                    console.log("vmia-wayland-input-ack", ++scene.inputCount, scene.preservedToken)
                return
            }
            if (event.key !== Qt.Key_F8) return
            event.accepted = true
            console.log("vmia-wayland-input-ack", ++scene.inputCount, scene.preservedToken)
        }
    }
"""
ENVIRONMENT = (
    "QT_QPA_PLATFORM=wayland", "XDG_RUNTIME_DIR=/tmp", "WAYLAND_DISPLAY=wayland-0",
    "GALLIUM_DRIVER=virpipe", "VTEST_SOCKET_NAME=/tmp/vmia-virgl",
    "QT_PLUGIN_PATH=/opt/vmia-qt-gpu/plugins", "QT_QPA_GENERIC_PLUGINS=vmia-gpu-recovery",
    "VMIA_GPU_DIRECT=1", "LD_LIBRARY_PATH=/opt/vmia-iosurface/lib", "VMIA_GPU_RECOVERY_TRACE=1",
    "QSG_INFO=1",
)
IOSURFACE_FRAME = re.compile(r"^vmia-iosurface-frame (\d+) (\d+)$", re.M)
# Darwin's sys/mman.h values, which Python does not expose.
MS_INVALIDATE = 0x0002
MS_SYNC = 0x0010
MINCORE_INCORE = 0x01


def clock_ns():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def post_key(pid, key):
    graphics = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    foundation = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
    graphics.CGPreflightPostEventAccess.restype = ctypes.c_bool
    graphics.CGEventCreateKeyboardEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint16, ctypes.c_bool]
    graphics.CGEventCreateKeyboardEvent.restype = ctypes.c_void_p
    graphics.CGEventPostToPid.argtypes = [ctypes.c_int, ctypes.c_void_p]
    graphics.CGEventPostToPid.restype = None
    graphics.CGEventSetFlags.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    graphics.CGEventSetFlags.restype = None
    foundation.CFRelease.argtypes = [ctypes.c_void_p]
    foundation.CFRelease.restype = None
    if not graphics.CGPreflightPostEventAccess():
        raise RuntimeError("Enable macOS event posting for the test driver")
    for down in (True, False):
        event = graphics.CGEventCreateKeyboardEvent(None, key, down)
        if not event:
            raise RuntimeError("Could not create a keyboard event")
        graphics.CGEventSetFlags(event, 0)
        graphics.CGEventPostToPid(pid, event)
        foundation.CFRelease(event)


class ProcBSDInfo(ctypes.Structure):
    _fields_ = [("ids", ctypes.c_uint32 * 12), ("comm", ctypes.c_char * 16), ("name", ctypes.c_char * 32),
                ("details", ctypes.c_uint32 * 6), ("start_sec", ctypes.c_uint64), ("start_usec", ctypes.c_uint64)]


def process_birth(pid):
    libproc = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
    libproc.proc_pidinfo.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int]
    libproc.proc_pidinfo.restype = ctypes.c_int
    data = ProcBSDInfo()
    if libproc.proc_pidinfo(pid, 3, 0, ctypes.byref(data), ctypes.sizeof(data)) != ctypes.sizeof(data):
        raise RuntimeError(f"Worker {pid} start time unavailable")
    before = clock_ns()
    realtime = time.time_ns()
    after = clock_ns()
    return data.start_sec * 1_000_000_000 + data.start_usec * 1000 + (before + after) // 2 - realtime


def await_value(process, get_value, description, timeout=30):
    deadline = time.monotonic() + timeout
    while process.poll() is None and time.monotonic() < deadline:
        value = get_value()
        if value:
            return value
        time.sleep(0.002)
    raise RuntimeError(f"Missing {description} (process status {process.poll()})")


def frames(trace):
    return [(int(window), int(usec) * 1000) for window, usec in IOSURFACE_FRAME.findall(trace.read_text())]


def probe_key(process, host_pid, trace, key, reply_count):
    marker = re.compile(rf"vmia-wayland-input-ack {reply_count} (\S+)")
    first_probe = next_probe = clock_ns()
    probes = 0

    def key_reply():
        nonlocal next_probe, probes
        reply = marker.search(trace.read_text())
        now = clock_ns()
        if not reply and now >= next_probe:
            post_key(host_pid, key)
            probes += 1
            next_probe = now + 50_000_000
        return reply

    reply = await_value(process, key_reply, f"keyboard acknowledgement in {trace}")
    return reply[1], first_probe, probes


def snapshot_cache(image, cold):
    # Inspect residency without reading the mapping. Invalidate only this
    # file, so the Wayland broker and the rest of the desktop stay warm.
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int64]
    libc.mmap.restype = ctypes.c_void_p
    libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
    libc.msync.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
    libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]

    with image.open("rb") as snapshot:
        size = os.fstat(snapshot.fileno()).st_size
        page = os.sysconf("SC_PAGE_SIZE")
        pages = (size + page - 1) // page
        flags = (ctypes.c_ubyte * pages)()
        mapping = libc.mmap(None, size, mmap.PROT_READ, mmap.MAP_SHARED, snapshot.fileno(), 0)
        if mapping == ctypes.c_void_p(-1).value:
            raise OSError(ctypes.get_errno(), "Cannot map the snapshot for its residency check")
        try:
            def resident_pages():
                if libc.mincore(mapping, size, flags):
                    raise OSError(ctypes.get_errno(), "Cannot check snapshot page residency")
                return sum(bool(flag & MINCORE_INCORE) for flag in flags)

            before = resident_pages()
            if cold and libc.msync(mapping, size, MS_SYNC | MS_INVALIDATE):
                raise OSError(ctypes.get_errno(), "Cannot invalidate the snapshot mapping")
            after = resident_pages()
            if cold and after:
                raise RuntimeError(f"Snapshot was still cached after invalidation ({after}/{pages} pages)")
        finally:
            libc.munmap(mapping, size)
    return {"snapshot_pages": pages, "snapshot_resident_before": before, "snapshot_resident_at_restore": after}


def check(contents, output, state, host, broker, channel, host_trace, generation, cold):
    launcher = contents / "Helpers/elfrun"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"
    source_trace = output / "source.log"
    restore_trace = output / "restore.log"
    image = state / f"qt-session-{generation}.snap"

    def qt_worker():
        prefix = f"{worker} {QML}"
        pids = [pid for pid, command in tree(host.pid).items() if command == prefix or command.startswith(prefix + " ")]
        return pids[0] if len(pids) == 1 else None

    options = ["--instance", broker, image, "--", QML]
    guest_env = [arg for value in ENVIRONMENT for arg in ("--env", value)]
    source_started = clock_ns()
    with source_trace.open("wb") as log, running([
            launcher, "checkpoint", "--session", *guest_env, *options, "/root/Recovery.qml",
    ], stdin=subprocess.PIPE, stdout=log, stderr=log) as source:
        wait_for_log(source, source_trace, "vmia-wayland-input-ready")
        wait_for_log(source, source_trace, "vmia Qt GPU recovery registered")
        initial = await_value(source, lambda: [f for f in frames(host_trace) if f[1] >= source_started],
                              f"IOSurface frames in {host_trace}")
        old_worker = await_value(source, qt_worker, "first Qt worker")
        old_renderer = renderer_pid(tree(host.pid), contents)
        assert old_renderer
        old_token, _, _ = probe_key(source, host.pid, source_trace, 0x62, 1)
        control(channel, "detach", f"ok absent {generation}")
        wait_for_log(source, source_trace, "vmia handled a window change while paused")
        source.send_signal(signal.SIGUSR2)
        assert source.wait(timeout=35) == 0, source_trace
        assert image.is_file() and old_worker not in tree(host.pid)
        assert old_renderer not in tree(host.pid)

    cache = snapshot_cache(image, cold)
    with restore_trace.open("wb") as log, running(
            [launcher, "restore", "--session", *options], stdin=subprocess.PIPE, stdout=log, stderr=log) as restored:
        new_worker = await_value(restored, qt_worker, "replacement Qt worker")
        assert new_worker != old_worker
        born = process_birth(new_worker)
        control(channel, "status", f"ok absent {generation}")
        previous_frames = frames(host_trace)
        new_token, input_sent, probes = probe_key(restored, host.pid, restore_trace, 0x64, 2)
        ack = clock_ns()
        assert old_token == new_token and frames(host_trace) == previous_frames

        attach = clock_ns()
        control(channel, "attach", f"ok attached {generation + 1}")
        attach_reply = clock_ns()
        markers = {
            "qrhi_create": "Creating QRhi with backend OpenGL",
            "gl_context": "Created OpenGL context",
            "qrhi_ready": "Created QRhi ",
            "qt_resume": f"vmia Qt GPU resumed {generation + 1}",
        }
        observed = {}

        def observe_qt():
            trace = restore_trace.read_text()
            now = clock_ns()
            for phase, marker in markers.items():
                if phase not in observed and marker in trace:
                    observed[phase] = now
            return "qt_resume" in observed

        await_value(restored, observe_qt, markers["qt_resume"])
        new_frames = await_value(restored, lambda: [f for f in frames(host_trace) if f[1] >= attach],
                                 f"reattached IOSurface frames in {host_trace}")
        window, first = new_frames[0]
        new_renderer = renderer_pid(tree(host.pid), contents)
        assert new_renderer and new_renderer != old_renderer and window == initial[0][0]
        # The scene quits after rendering 60 new frames, freeing its window and
        # stream before the next trial starts against the same desktop.
        assert restored.wait(timeout=20) == 0, restore_trace
        frames_in_two_seconds = sum(window == wid and first <= t < first + 2_000_000_000
                                    for wid, t in frames(host_trace))
        assert frames_in_two_seconds > 1, f"Rendering stopped after the first frame. See {host_trace}"

    assert born <= input_sent <= ack <= attach <= first
    replay_refused = None
    if cold and generation == 1:
        # Confirm that cooling the exact same image cannot rewind the consumed
        # Wayland stream or replay the compositor side of the conversation.
        snapshot_cache(image, cold=True)
        replay = subprocess.run([launcher, "restore", "--session", *options],
                                input=b"", capture_output=True, timeout=15)
        (output / "replay.log").write_bytes(replay.stderr)
        replay_refused = replay.returncode == 125 and not replay.stdout and b"Stale" in replay.stderr
        assert replay_refused, replay
    snapshot_bytes = image.stat().st_size
    image.unlink()
    return {
        "old_worker": old_worker, "new_worker": new_worker, "window": window,
        "old_renderer": old_renderer, "new_renderer": new_renderer, "snapshot_bytes": snapshot_bytes,
        **cache, "worker_to_key_ack_ms": (ack - born) / 1e6, "key_to_ack_ms": (ack - input_sent) / 1e6,
        "attach_to_first_frame_ms": (first - attach) / 1e6, "worker_to_first_frame_ms": (first - born) / 1e6,
        "attach_to_control_reply_ms": (attach_reply - attach) / 1e6,
        **{f"attach_to_{phase}_log_ms": (seen - attach) / 1e6 for phase, seen in observed.items()},
        "frames_in_two_seconds": frames_in_two_seconds,
        "input_probe_attempts": probes,
        "same_image_replay_refused": replay_refused,
    }


def measure(contents, output, state, trials, cold):
    home = state / "desktop/home"
    home.mkdir(parents=True)
    (home / "Benchmark.qml").write_bytes(Path(__file__).with_name("qt_quick_gpu.qml").read_bytes())
    (home / "Recovery.qml").write_text(SCENE.replace("    onSceneGraphInitialized:",
                                                    INPUT_PROBE + "    onSceneGraphInitialized:", 1))
    launcher = contents / "Helpers/elfrun"
    host_trace = output / "desktop.log"
    channel, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    with channel, child, host_trace.open("wb") as out, desktop_instance([
            contents / "MacOS/vmia", "shell", "--gpu-direct", "--gpu-control-fd", str(child.fileno()),
            "/bin/sleep", "600",
    ], launcher, env=dict(os.environ, VMIA_HOME=str(state), VMIA_FRAME_TRACE="1", VMIA_GPU_RECOVERY_TRACE="1"),
            pass_fds=(child.fileno(),), stdin=subprocess.DEVNULL, stdout=out, stderr=out) as (host, broker):
        child.close()
        channel.settimeout(12)
        prefix = f"{launcher} instance "
        broker_pid = next(pid for pid, command in tree(host.pid).items()
                          if command.startswith(prefix) and command.endswith(f" {broker}"))
        for generation in range(1, trials + 1):
            trial = output / str(generation)
            trial.mkdir()
            result = check(contents, trial, state, host, broker, channel, host_trace, generation, cold)
            assert broker_pid in tree(host.pid), "The desktop broker exited during a trial"
            result["wayland_broker_pid"] = broker_pid
            (trial / "results.json").write_text(json.dumps(result, indent=2) + "\n")
            print(json.dumps(result), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--trials", type=int, default=1)
    parser.add_argument("--cold-cache", action="store_true", help="Require zero resident snapshot pages before restore")
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
    args.output.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(prefix="vmia-qt-checkpoint-") as temporary:
        measure(args.app.resolve() / "Contents", args.output, Path(temporary), args.trials, args.cold_cache)
