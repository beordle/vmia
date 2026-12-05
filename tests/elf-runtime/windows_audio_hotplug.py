#!/usr/bin/env python3
"""Exercise host audio hotplug or endpoint switching with one Alpine GStreamer app."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import time
import uuid

from usb_camera import await_output, finish


MONO_BYTES_PER_SECOND = 48000 * 2
PCM_WINDOW = MONO_BYTES_PER_SECOND // 3
ROUTE = re.compile(
    r"elfrun audio: route=(\w+) played_bytes=(\d+) captured_bytes=(\d+) "
    r"discarded_bytes=(\d+) silence_bytes=(\d+)"
)
OPENED = re.compile(
    r"elfrun audio: opened direction=(\w+) id=(.+?) index=(?:\d+|mapper) played_bytes=(\d+) captured_bytes=(\d+)"
)


def capture_size(path):
    return path.stat().st_size // 2 * 2 if path.exists() else 0


def await_capture(guest, log, capture, start, *, silent):
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        size = capture_size(capture)
        if size >= start + PCM_WINDOW:
            with capture.open("rb") as stream:
                stream.seek(size - PCM_WINDOW)
                pcm = stream.read(PCM_WINDOW)
            if len(pcm) == PCM_WINDOW and bool(any(pcm)) != silent:
                return size
        if guest.poll() is not None:
            break
        time.sleep(0.05)
    raise RuntimeError(f"no new {'silent' if silent else 'non-silent'} microphone window\n{log.read_text()}")


def stream_ids(out, phase):
    streams = []
    for direction in ("playback", "capture"):
        lines = (out / f"{phase}-{direction}").read_text().splitlines()
        assert len(lines) == 1, lines
        streams.append(tuple(lines[0].split()[:3]))
    return tuple(streams)


def selected_endpoints(command, out, output, input_device):
    listing = subprocess.check_output([*command, "audio", "devices"], timeout=30).decode()
    (out / "devices.tsv").write_text(listing)
    devices = [line.split("\t") for line in listing.splitlines()[1:]]
    result = {}
    for direction, requested in (("output", output), ("input", input_device)):
        options = [row for row in devices if len(row) == 4 and row[0] == direction]
        matching = [row for row in options if requested in (row[1], row[3])]
        assert len(matching) == 1, (requested, options)
        assert any(row[2] == "yes" for row in options) and matching[0][2] != "yes", options
        result[direction] = matching[0][1]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("worker", type=Path)
    parser.add_argument("rootfs", type=Path, help="Alpine rootfs pack with PulseAudio and GStreamer")
    parser.add_argument("busybox", type=Path, help="file containing the pack's x86-64 BusyBox ELF")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--wine", type=Path)
    parser.add_argument("--bottle", help="CrossOver bottle")
    parser.add_argument("--service", default="/usr/libexec/vmia-audio-service")
    parser.add_argument("--plugin-path", default="/usr/lib/vmia-gst-probe")
    parser.add_argument("--select-output", help="switch to this non-default output ID or exact name")
    parser.add_argument("--select-input", help="switch to this non-default input ID or exact name")
    args = parser.parse_args()
    if args.bottle and not args.wine:
        parser.error("--bottle requires --wine")
    if bool(args.select_input) != bool(args.select_output):
        parser.error("device-switch testing needs both --select-input and --select-output")

    def windows_path(path):
        path = str(path.resolve())
        return "Z:" + path.replace("/", "\\") if args.wine else path

    command = [str(args.wine)] if args.wine else []
    if args.bottle:
        command += ["--bottle", args.bottle]
    command.append(windows_path(args.worker))
    control = "vmia-audio-" + uuid.uuid4().hex
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    selected = selected_endpoints(command, out, args.select_output, args.select_input) if args.select_output else None
    shutil.copyfile(Path(__file__).parent / "fixtures/windows_audio_hotplug.sh", out / "audio-hotplug.sh")
    log = out / "guest.log"
    capture = out / "capture.raw"
    with log.open("wb") as stream:
        guest = subprocess.Popen(
            [*command, "run", "--cpu=x86-64-v2", "--env-clear", "--env", "PATH=/bin:/usr/bin:/sbin:/usr/sbin",
             "--audio", "--stats", "--control", control, "--mount", f"/qa={windows_path(out)}",
             "--rootfs", windows_path(args.rootfs), "--argv0", "sh", windows_path(args.busybox),
             "/qa/audio-hotplug.sh", args.service, args.plugin_path],
            stdin=subprocess.PIPE, stdout=stream, stderr=subprocess.STDOUT,
        )

    def checkpoint(phase):
        guest.stdin.write((phase + "\n").encode())
        guest.stdin.flush()
        await_output(guest, log, f"gst: {phase} pid=", timeout=45)

    def change(action):
        subprocess.run([*command, "control", control, f"audio-{action}"], check=True, timeout=30)
        await_output(guest, log, f"elfrun audio: route={action}ed")

    try:
        await_output(guest, log, "gst: start pid=", timeout=90)
        before = await_capture(guest, log, capture, 0, silent=False)
        checkpoint("before")
        if selected:
            invalid = subprocess.run([*command, "control", control, "audio-select", "output", "missing-endpoint"],
                                     capture_output=True, timeout=30)
            assert invalid.returncode == 1, invalid
            for direction, endpoint in selected.items():
                subprocess.run([*command, "control", control, "audio-select", direction, endpoint],
                               check=True, timeout=30)
                await_output(guest, log, f"elfrun audio: opened direction={direction} id={endpoint} index=")
                # Allow any samples already queued on the old route to reach the guest.
                after = await_capture(guest, log, capture, capture_size(capture) + MONO_BYTES_PER_SECOND,
                                      silent=False)
        else:
            change("detach")
            during = await_capture(guest, log, capture, capture_size(capture), silent=True)
            change("attach")
            after = await_capture(guest, log, capture, capture_size(capture), silent=False)
        checkpoint("after")
        assert guest.wait(30) == 0, log.read_text()
        output = log.read_text()

        pids = re.findall(r"gst: (?:start|before|after) pid=(\d+)", output)
        assert len(pids) == 3 and len(set(pids)) == 1, pids
        assert stream_ids(out, "before") == stream_ids(out, "after")
        final = re.search(r"elfrun audio: played_bytes=(\d+) captured_bytes=(\d+)", output)
        assert final, output
        print(f"same GStreamer PID {pids[0]} and PulseAudio streams {stream_ids(out, 'after')}")
        if selected:
            opened = {(direction, device): counters for direction, device, *counters in OPENED.findall(output)}
            for direction, endpoint in selected.items():
                assert (direction, "default") in opened, opened
                assert all(int(end) > int(start) for start, end in zip(opened[direction, endpoint], final.groups()))
                print(f"switched {direction} to {endpoint}")
            print(f"non-silent capture before and after switching: {before} -> {after} bytes")
        else:
            first, second = ROUTE.findall(output)
            assert (first[0], second[0]) == ("detached", "attached"), (first, second)
            assert first[1:3] == second[1:3] and all(int(value) > 0 for value in first[1:3]), (first, second)
            assert all(int(end) > int(start) for start, end in zip(first[3:], second[3:])), (first, second)
            assert all(int(end) > int(start) for start, end in zip(second[1:3], final.groups())), output
            print(f"capture before, while silent, and after reattach: {before} -> {during} -> {after} bytes")
            print(f"detached discarded_bytes={int(second[3]) - int(first[3])} "
                  f"silence_bytes={int(second[4]) - int(first[4])}")
        print(final.group(0))
    finally:
        finish(guest)


if __name__ == "__main__":
    main()
