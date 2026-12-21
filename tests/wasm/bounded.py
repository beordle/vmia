#!/usr/bin/env python3
"""Runs a command that must end within a limit (tests/wasm/run.sh's `bounded`).

    python3 tests/wasm/bounded.py SECONDS MARKER COMMAND [ARGUMENT...]

The command runs in a process group of its own, with this process's standard streams (standard input
from /dev/null when that is a terminal: a process group not in the foreground cannot read it). Its
status is this one's (128 + N for a signal N). When it has not ended after SECONDS, the whole group
is killed, MARKER is made, and the status is 124. When this process is told to end (the job was
cancelled), it ends the group first: nothing it started is left running.
"""

import os
import signal
import subprocess
import sys


def main() -> int:
    if len(sys.argv) < 4:
        print("usage: bounded.py SECONDS MARKER COMMAND [ARGUMENT...]", file=sys.stderr)
        return 2
    limit, marker, command = float(sys.argv[1]), sys.argv[2], sys.argv[3:]
    stdin = subprocess.DEVNULL if sys.stdin is not None and sys.stdin.isatty() else None
    try:
        child = subprocess.Popen(command, stdin=stdin, preexec_fn=os.setpgrp)
    except OSError as error:
        print(f"bounded.py: {command[0]}: {error.strerror}", file=sys.stderr)
        return 127

    def end_group() -> None:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def on_signal(number: int, _frame: object) -> None:
        end_group()
        child.wait()
        sys.exit(128 + number)

    for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(number, on_signal)
    try:
        status = child.wait(timeout=limit)
    except subprocess.TimeoutExpired:
        end_group()
        child.wait()
        with open(marker, "w", encoding="utf-8"):
            pass
        return 124
    # What the command left behind in its group (a child it did not wait for) goes with it.
    end_group()
    return 128 - status if status < 0 else status


if __name__ == "__main__":
    sys.exit(main())
