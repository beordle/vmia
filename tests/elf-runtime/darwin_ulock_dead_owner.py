#!/usr/bin/env python3
"""Compare an unfair lock whose owner exited on native macOS and VMIA."""

import argparse
import os
import pathlib
import subprocess
import tempfile


def run(argv, *, live=False, vmia=None, name=None):
    with tempfile.TemporaryFile() as output:
        process = subprocess.Popen(argv, stdout=output, stderr=subprocess.STDOUT)
        try:
            status = process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            if vmia and name:
                subprocess.run([vmia, "stop", name], check=False, timeout=10)
            process.kill()
            process.wait(timeout=10)
            raise AssertionError(f"dead owner left a waiter blocked: {argv[0]}")
        output.seek(0)
        transcript = output.read().decode(errors="replace")
    assert ("owner ready" if live else "owner exited") in transcript, transcript
    assert ("acquired" in transcript) == live, transcript
    assert (status == 0) == live, (status, transcript)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vmia")
    args = parser.parse_args()
    source = pathlib.Path(__file__).parent / "fixtures/darwin_ulock_dead_owner.c"
    with tempfile.TemporaryDirectory(prefix="vmia-ulock-dead-owner-") as directory:
        fixture = pathlib.Path(directory) / "dead-owner"
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(source), "-o", str(fixture)], check=True)
        run([str(fixture)])
        run([str(fixture), "--live"], live=True)
        run([str(fixture), "--main-owner"], live=True)
        name = f"vmia-ulock-dead-owner-{os.getpid()}"
        base = [args.vmia, "run", "--name", name, "--rm", "--engine", "shadow", "--egress", "deny",
                "--root", "/:ro", str(fixture)]
        run(base, vmia=args.vmia, name=name)
        run(base + ["--live"], live=True, vmia=args.vmia, name=name)
        run(base + ["--main-owner"], live=True, vmia=args.vmia, name=name)
    print("unfair lock: live, initial-thread and dead owners match native macOS")


if __name__ == "__main__":
    main()
