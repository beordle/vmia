"""Bound concurrent Darwin tests and detect faults racing a successful Shadow exit."""

import os
import signal
import subprocess
import sys


def run(label, command):
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          start_new_session=True) as proc:
        try:
            output, _ = proc.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            raise SystemExit(f"{label} timed out") from None
    # _exit(0) can win the race to report status while a sibling is already faulting.
    if proc.returncode or b"VMIA DARWIN CRASH" in output or b"translated ARM64 stopped" in output:
        sys.stderr.buffer.write(output)
        raise SystemExit(f"{label} failed with status {proc.returncode}")


if __name__ == "__main__":
    vmia, fixture, label, repeats, *args = sys.argv[1:]
    run(f"native {label}", [fixture, *args])
    for attempt in range(1, int(repeats) + 1):
        run(f"Shadow {label} attempt {attempt}",
            [vmia, "run", "--engine", "shadow", "--egress", "deny", "--root", "/:ro",
             "--debug", "darwin-diag-stderr", fixture, *args])
