"""Check Settings navigation clicks at the macOS viewer control socket."""
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile


def click(vm, control, x, y):
    return subprocess.run([vm, "trace-darwin", "hid", control, "click", str(x), str(y)],
                          capture_output=True, text=True, timeout=5)


def check(vm):
    with tempfile.TemporaryDirectory(dir="/private/tmp") as folder:
        control = Path(folder) / "viewer"
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as listener:
            listener.bind(str(control))
            listener.settimeout(2)
            for x, y in [(626, 233), (506, 40)] * 2:
                result = click(vm, control, x, y)
                assert result.returncode == 0, result.stderr
                for button in (0, 1, 0):
                    packet = struct.unpack("=6I", listener.recv(256))
                    expected = (0x31464C45, 10, 0, x * 32767 // 1280, y * 32767 // 720, button)
                    assert packet == expected, (packet, expected)
        # Fill a connected queue at different stages. Kernel accounting for
        # attached descriptors can vary, so use the accepted prefix to infer
        # which phase the command should report. Never re-send that prefix.
        for size in (16, 64, 256):
            control = Path(folder) / f"limited-{size}"
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as listener:
                listener.bind(str(control))
                listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, size)
                result = click(vm, control, 506, 40)
                listener.setblocking(False)
                accepted = []
                try:
                    while True:
                        accepted.append(struct.unpack("=6I", listener.recv(256))[-1])
                except BlockingIOError:
                    pass
                assert accepted == [0, 1, 0][:len(accepted)], accepted
                if size == 16:
                    assert not accepted, accepted
                if len(accepted) == 3:
                    assert result.returncode == 0, result
                else:
                    phase = ("move", "down", "up")[len(accepted)]
                    assert result.returncode == 1 and f"pointer {phase} at 506 40" in result.stderr, result
    print("Darwin HID: two round trips and failure on an unavailable pointer queue passed")


if __name__ == "__main__":
    check(sys.argv[1])
