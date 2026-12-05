#!/usr/bin/env python3
"""Exercise System V mappings and semaphores across two Darwin instance brokers."""

import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time
from contextlib import contextmanager


def wait_until(process, predicate, timeout, log):
    deadline = time.monotonic() + timeout
    while process.poll() is None and time.monotonic() < deadline:
        if value := predicate():
            return value
        time.sleep(0.05)
    raise RuntimeError(log.read_text(errors="replace"))


@contextmanager
def instance(elfrun, rootfs, home, control, log):
    with log.open("w") as stream:
        broker = subprocess.Popen([elfrun, "instance", "--rootfs", rootfs, "--home", home, control],
                                  stdin=subprocess.DEVNULL, stdout=stream, stderr=stream)
    try:
        wait_until(broker, control.is_socket, 20, log)
        yield
    finally:
        if broker.poll() is None:
            subprocess.run([elfrun, "instance-stop", control], check=True, timeout=8)
            assert broker.wait(timeout=10) == 0
        assert not control.exists()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("probe", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    contents = args.app.resolve() / "Contents"
    elfrun = contents / "Helpers/elfrun"
    rootfs = contents / "Resources/Alpine"
    output = args.output.resolve()
    output.mkdir()
    home = output / "home"
    home.mkdir()
    shutil.copy2(args.probe, home / "sysv")
    os.chmod(home / "sysv", 0o755)
    image = output / "sysv.vmiasnap"
    captured = output / "capture.log"

    with tempfile.TemporaryDirectory(prefix="vmia-sysv-checkpoint-") as tmp:
        control = Path(tmp) / "control"
        with instance(elfrun, rootfs, home, control, output / "source-broker.log"):
            with captured.open("w") as stream:
                command = [elfrun, "checkpoint", "--instance", control, image, "--", "/root/sysv"]
                child = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=stream, stderr=stream)
            try:
                original = wait_until(child, lambda: next((line for line in captured.read_text().splitlines()
                                                           if line.startswith("System V ready pid=")), None),
                                      20, captured)
                child.send_signal(signal.SIGUSR2)
                assert child.wait(timeout=25) == 0, captured.read_text()
            finally:
                if child.poll() is None:
                    child.terminate()
                    child.wait(timeout=8)
        assert image.is_file()
        attributes = subprocess.check_output(["/usr/bin/xattr", image], text=True).splitlines()
        assert "com.apple.quarantine" not in attributes, attributes
        with instance(elfrun, rootfs, home, control, output / "restored-broker.log"):
            (home / "continue").touch()
            result = subprocess.run([elfrun, "restore", "--instance", control, image],
                                    stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=25)
            (output / "restore.log").write_text(result.stdout + result.stderr)
            assert result.returncode == 0, result.stderr
            assert result.stdout.strip() == original.replace("ready", "resumed"), result.stdout
    print("PASS System V cold restore kept the guest PID, shared aliases, protections and semaphores")


if __name__ == "__main__":
    main()
