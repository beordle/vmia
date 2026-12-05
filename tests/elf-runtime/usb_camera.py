#!/usr/bin/env python3
"""Exercise camera hotplug on Darwin, Windows, or with guest snapshot/restore on Linux."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import uuid


def await_output(process, log, marker, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        output = log.read_text()
        if marker in output:
            return
        status = process.poll()
        if status is not None:
            raise RuntimeError(f"worker exited with {status}, waiting for {marker!r}\n{output}")
        time.sleep(0.05)
    raise TimeoutError(f"waiting for {marker!r}\n{log.read_text()}")


def start(command, log, env=None):
    with log.open("wb") as stream:
        return subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT, env=env)


def finish(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(5)


def first_cycle(worker, log, change):
    await_output(worker, log, "camera: ready absent")
    change("attach")
    await_output(worker, log, "camera: initial frames")
    change("detach")
    await_output(worker, log, "camera: unplugged, old fd invalid")


def darwin(elfrun, rootfs, out):
    control = out / "instance.sock"
    server_log, log = out / "supervisor.log", out / "guest.log"
    server = start([elfrun, "instance", "--rootfs", rootfs, control], server_log)
    guest = None
    try:
        deadline = time.monotonic() + 10
        while not control.is_socket():
            if server.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(server_log.read_text())
            time.sleep(0.05)
        guest = start([elfrun, "run", "--instance", control, "/probe"], log)

        def change(action):
            subprocess.run([elfrun, "instance-camera", control, action], check=True, timeout=10)

        first_cycle(guest, log, change)
        await_output(guest, log, "camera: guest continues without video0")
        change("attach")
        await_output(guest, log, "camera: replug produces frames, old fd stays invalid")
        assert guest.wait(10) == 0, log.read_text()
        print(log.read_text(), end="")
    finally:
        if server.poll() is None and control.is_socket():
            subprocess.run([elfrun, "instance-stop", control], timeout=10, check=False)
        if guest:
            finish(guest)
        finish(server)


def linux(worker, rootfs, out):
    snapshot = out / "camera.snap"
    src_log, dst_log = out / "source.log", out / "restored.log"
    source_control, destination_control = out / "source.ctl", out / "restored.ctl"
    env = dict(os.environ, ELFRUN_ROOT=str(rootfs), ELFRUN_CPU="x86-64-v2", ELFRUN_ENGINE="shadow")

    def command(control, text):
        # Readiness is reported by the running guest. Nonblocking open avoids a hung
        # test if an early worker failure removes the reader between commands.
        fd = os.open(control, os.O_WRONLY | os.O_NONBLOCK)
        try:
            os.write(fd, (text + "\n").encode())
        finally:
            os.close(fd)

    source = start([worker, "/probe"], src_log, dict(env, ELFRUN_CONTROL=str(source_control)))
    destination = None
    try:
        def change(action):
            if action == "detach":
                live_snapshot = out / "attached.snap"
                command(source_control, f"snapshot {live_snapshot}")
                await_output(source, src_log, "unplug the camera before taking a snapshot")
                assert not live_snapshot.exists()
            command(source_control, f"camera-{action}")

        first_cycle(source, src_log, change)
        command(source_control, f"snapshot-exit {snapshot}")
        assert source.wait(30) == 0 and snapshot.is_file(), src_log.read_text()

        destination = start([worker, "--restore", snapshot], dst_log, dict(env, ELFRUN_CONTROL=str(destination_control)))
        await_output(destination, dst_log, "camera: guest continues without video0")
        assert "camera: ready absent" not in dst_log.read_text(), "the guest restarted instead of resuming"
        command(destination_control, "camera-attach")
        await_output(destination, dst_log, "camera: replug produces frames, old fd stays invalid")
        assert destination.wait(15) == 0, dst_log.read_text()
        print(src_log.read_text(), dst_log.read_text(), sep="camera: restored process\n", end="")
    finally:
        if destination:
            finish(destination)
        finish(source)


def await_duplex(process, log, marker, previous=(0, 0)):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        output = log.read_text()
        after = output.partition(marker)[2]
        for match in re.finditer(r"audio: duplex played=(\d+) captured=(\d+) peak=(\d+)", after):
            played, captured, peak = map(int, match.groups())
            if played > previous[0] and captured > previous[1] and peak > 0:
                return played, captured
        if process.poll() is not None:
            break
        time.sleep(0.05)
    raise RuntimeError(f"no live duplex audio after {marker!r}\n{log.read_text()}")


def windows(worker, rootfs, out, wine, audio):
    def host_path(path):
        return "Z:" + str(path).replace("/", "\\") if wine else str(path)

    command = [*wine, host_path(worker)]
    control = f"vmia-camera-{uuid.uuid4().hex}"
    probe = host_path(rootfs / "probe")
    log = out / "guest.log"
    audio_options = ["--audio", "--stats"] if audio else []
    guest = start([*command, "run", "--cpu=x86-64-v2", "--control", control, *audio_options, probe], log)
    try:
        def change(action):
            subprocess.run([*command, "control", control, f"camera-{action}"], check=True, timeout=30)

        await_output(guest, log, "camera: ready absent", timeout=60)
        if audio:
            before = await_duplex(guest, log, "camera: ready absent")
        first_cycle(guest, log, change)
        if audio:
            detached = await_duplex(guest, log, "camera: unplugged, old fd invalid", before)
        await_output(guest, log, "camera: guest continues without video0")
        change("attach")
        await_output(guest, log, "camera: replug produces frames, old fd stays invalid")
        if audio:
            await_duplex(guest, log, "camera: replug produces frames, old fd stays invalid", detached)
        assert guest.wait(15) == 0, log.read_text()
        if audio:
            counters = re.search(r"elfrun audio: played_bytes=(\d+) captured_bytes=(\d+)", log.read_text())
            assert counters and all(int(count) > 48000 for count in counters.groups()), log.read_text()
        print(log.read_text(), end="")
    finally:
        finish(guest)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("darwin", "linux", "windows"))
    parser.add_argument("worker", type=Path)
    parser.add_argument("rootfs", type=Path, help="directory containing the guest fixture as /probe")
    parser.add_argument("--out", type=Path, help="keep the run's logs and snapshot here")
    parser.add_argument("--wine", type=Path, help="run the Windows worker through this Wine executable")
    parser.add_argument("--bottle", help="CrossOver bottle passed to --wine")
    parser.add_argument("--audio", action="store_true", help="test simultaneous PCM using the combined Windows fixture")
    args = parser.parse_args()
    worker, rootfs = args.worker.resolve(), args.rootfs.resolve()
    if args.bottle and not args.wine:
        parser.error("--bottle requires --wine")
    if args.wine and args.backend != "windows":
        parser.error("--wine requires the Windows backend")
    if args.audio and args.backend != "windows":
        parser.error("--audio requires the Windows backend")
    wine = [str(args.wine)] if args.wine else []
    if args.bottle:
        wine += ["--bottle", args.bottle]

    def test(out):
        if args.backend == "windows":
            windows(worker, rootfs, out, wine, args.audio)
        elif args.backend == "linux":
            linux(worker, rootfs, out)
        else:
            darwin(worker, rootfs, out)

    if args.out:
        args.out.mkdir(parents=True, exist_ok=False)
        test(args.out.resolve())
    else:
        # Darwin AF_UNIX controls have a short path limit.
        tmp = None if args.backend == "windows" and not wine else "/tmp"
        with tempfile.TemporaryDirectory(prefix="vcam-", dir=tmp) as directory:
            test(Path(directory))


if __name__ == "__main__":
    main()
