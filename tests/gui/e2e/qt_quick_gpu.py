#!/usr/bin/env python3
"""Compare the same Qt Quick scene in a bundled macOS VMIA rootfs."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import shutil
import signal
import statistics
import subprocess
import tempfile
import time


class Rusage(ctypes.Structure):
    # Darwin's rusage_info_v0 begins with a UUID, then ten uint64_t values.
    _fields_ = [("uuid", ctypes.c_uint8 * 16), ("values", ctypes.c_uint64 * 10)]


proc_pid_rusage = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True).proc_pid_rusage
proc_pid_rusage.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(Rusage)]
proc_pid_rusage.restype = ctypes.c_int


def cpu_timebase():
    values = (ctypes.c_uint32 * 2)()
    if ctypes.CDLL(None).mach_timebase_info(ctypes.byref(values)) != 0 or not values[1]:
        raise RuntimeError("Cannot read the Mach timebase")
    return values[0] / values[1]


def tree(pid):
    result = subprocess.check_output(["/bin/ps", "-axww", "-o", "pid=,ppid=,command="], text=True)
    children = {}
    commands = {}
    for line in result.splitlines():
        child, parent, command = line.split(maxsplit=2)
        child = int(child)
        commands[child] = command
        children.setdefault(int(parent), []).append(child)
    pending = [pid]
    for child in pending:
        pending.extend(children.get(child, ()))
    return {child: commands[child] for child in pending if child in commands}


def cpu_sample(processes):
    totals = {}
    for pid in processes:
        data = Rusage()
        if proc_pid_rusage(pid, 0, ctypes.byref(data)) == 0:
            totals[pid] = sum(data.values[:2])
    return totals


def wait_for_log(process, log, marker, timeout=40):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        output = log.read_text(errors="replace")
        for line in output.splitlines():
            if marker in line:
                return line.split(marker, 1)[1]
        if process.poll() is not None:
            raise RuntimeError(f"VMIA exited with {process.returncode} before {marker}. See {log}")
        time.sleep(0.035)
    raise RuntimeError(f"Timed out waiting for {marker}. See {log}")


def layer_intervals(log, direct):
    measurement = log.split("qml: vmia-bench-start", 1)[1].split("qml: vmia-bench-end", 1)[0]
    stamps = {}
    for line in measurement.splitlines():
        if line.startswith(("vmia-frame ", "vmia-iosurface-frame ")):
            tag, window, micros = line.split()
            if direct != (tag == "vmia-iosurface-frame"):
                raise RuntimeError(f"A benchmark frame used the wrong presentation path ({tag})")
            stamps.setdefault(window, []).append(int(micros))
    if len(stamps) != 1:
        raise RuntimeError(f"Expected one animated window, found {len(stamps)}")
    times = next(iter(stamps.values()))
    return [(end - start) / 1000 for start, end in zip(times, times[1:])]


def run(contents, output, mode, trace=False):
    log = output.with_suffix(".log")
    benchmark_trace = output.with_suffix(".trace")
    broker = contents / "Helpers/elfrun"
    renderer = contents / "Helpers/virgl_test_server"
    vmia = contents / "MacOS/vmia"
    rootfs = contents / "Resources/Alpine"
    worker = contents / "Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"

    with tempfile.TemporaryDirectory(prefix="vmia-qt-quick-") as temporary:
        state = Path(temporary).resolve()
        home = state / "desktop/home"
        home.mkdir(parents=True)
        shutil.copyfile(Path(__file__).with_suffix(".qml"), home / "benchmark.qml")
        options = {"gpu": ["--gpu"], "direct": ["--gpu-direct"], "llvmpipe": ["--gui"]}[mode]
        command = [vmia, "shell", *options, "/bin/sh", "-c",
                   "QSG_INFO=1 exec /usr/lib/qt6/bin/qmlscene /root/benchmark.qml"]
        with log.open("wb") as stream:
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=stream,
                                       stderr=stream, start_new_session=True,
                                       env=dict(os.environ, VMIA_HOME=str(state), VMIA_FRAME_TRACE="1"))
        trace_process = None
        try:
            wait_for_log(process, log, "vmia-bench-start")
            start = time.monotonic()
            processes = tree(process.pid)
            before = cpu_sample(processes)
            if not any(line.startswith(f"{broker} instance --rootfs {rootfs} ") for line in processes.values()):
                raise RuntimeError("The broker did not open the bundled rootfs")
            if not any(line.startswith(f"{worker} ") for line in processes.values()):
                raise RuntimeError("The guest did not execute the bundled worker")
            gpu_pid = next((pid for pid, line in processes.items() if line.startswith(f"{renderer} ")), None)
            if (gpu_pid is not None) != (mode != "llvmpipe"):
                raise RuntimeError(f"Unexpected host renderer for {mode}")
            if (state / "desktop/rootfs").exists() or list((state / "runtimes").iterdir()):
                raise RuntimeError("Startup materialized another rootfs or runtime")

            if trace:
                with output.with_suffix(".xctrace.log").open("wb") as stream:
                    trace_process = subprocess.Popen(
                        ["/usr/bin/xcrun", "xctrace", "record", "--template", "Metal System Trace",
                         "--attach", str(gpu_pid), "--time-limit", "3s", "--output", benchmark_trace],
                        stdin=subprocess.DEVNULL, stdout=stream, stderr=stream)

            wait_for_log(process, log, "vmia-bench-end")
            after = cpu_sample(processes)
            elapsed = time.monotonic() - start
            frame_times = layer_intervals(log.read_text(errors="replace"), mode == "direct")
            if not frame_times or before.keys() != after.keys():
                raise RuntimeError("Missing frames or a measured process exited early")
            if process.wait(timeout=8):
                raise RuntimeError(f"VMIA exited with {process.returncode}. See {log}")
            if trace_process is not None and trace_process.wait(timeout=180):
                raise RuntimeError(f"Metal trace recording failed. See {output.with_suffix('.xctrace.log')}")
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                process.wait(timeout=6)
            if trace_process is not None and trace_process.poll() is None:
                trace_process.terminate()
                trace_process.wait(timeout=8)

    renderer_log = log.read_text(errors="replace")
    if any(error in renderer_log for error in ("VTEST_CLIENT_ERROR", "Unable to get a valid fd",
                                               "Framebuffer incomplete", "lost connection")):
        raise RuntimeError(f"The graphics stack reported a rendering failure. See {log}")
    if mode != "llvmpipe":
        if "RENDERER: virgl" not in renderer_log or "ANGLE Metal Renderer: Apple" not in renderer_log:
            raise RuntimeError(f"Qt did not render through VirGL and Apple Metal. See {log}")
    elif "RENDERER: llvmpipe" not in renderer_log:
        raise RuntimeError(f"Qt did not use llvmpipe for the baseline. See {log}")

    mach_to_percent = cpu_timebase() / elapsed / 1e7
    result = {"mode": mode, "elapsed_s": elapsed, "frame_count": len(frame_times),
              "median_frame_ms": statistics.median(frame_times),
              "p95_frame_ms": statistics.quantiles(frame_times, n=20, method="inclusive")[18],
              "cpu_percent": sum(after[pid] - before[pid] for pid in after) * mach_to_percent,
              "process_cpu_percent": [{"command": processes[pid],
                                       "cpu_percent": (after[pid] - before[pid]) * mach_to_percent}
                                      for pid in after],
              "frame_ms": frame_times}
    output.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{mode}: {result['cpu_percent']:.1f}% CPU, {len(frame_times)} frame intervals, "
          f"{result['median_frame_ms']:.1f} ms median, {result['p95_frame_ms']:.1f} ms p95", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--mode", choices=("gpu", "direct", "llvmpipe", "both", "compare-direct"), default="both")
    parser.add_argument("--trials", type=int, default=1)
    parser.add_argument("--metal-trace", action="store_true")
    options = parser.parse_args()
    if options.trials < 1 or (options.metal_trace and
                             (options.mode not in ("gpu", "direct") or options.trials != 1)):
        parser.error("a Metal recording requires one GPU trial")
    contents = options.app.resolve() / "Contents"
    options.output.mkdir(parents=True, exist_ok=True)
    for trial in range(options.trials):
        comparisons = {"both": ["llvmpipe", "gpu"], "compare-direct": ["gpu", "direct"]}
        modes = comparisons.get(options.mode, [options.mode])
        if trial % 2:
            modes.reverse()
        for mode in modes:
            run(contents, options.output / f"{mode}-{trial + 1}", mode, options.metal_trace)


if __name__ == "__main__":
    main()
