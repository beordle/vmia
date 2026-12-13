"""Check pointer clicks and keyboard delivery at the macOS viewer control socket."""
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile


def click(vm, control, x, y):
    return subprocess.run([vm, "trace-darwin", "hid", control, "click", str(x), str(y)],
                          capture_output=True, text=True, timeout=5)


def keyboard(vm, folder):
    for size in (1024, 16, 64, 128, 256):
        control = Path(folder) / f"keyboard-{size}"
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as listener:
            listener.bind(str(control))
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, size)
            listener.setblocking(False)
            if size == 1024:
                for action, text in (("type", "Aa0☃"), ("key", "0x28bad"), ("key", "0x28xyz")):
                    result = subprocess.run([vm, "trace-darwin", "hid", control, action, text],
                                            capture_output=True, text=True, timeout=5)
                    assert result.returncode == 2 and text not in result.stderr, result
                    try:
                        listener.recv(256)
                    except BlockingIOError:
                        pass
                    else:
                        raise AssertionError("Unexpected partial keyboard input")
            for action, text, reports in (("type", "Aa0", [0x40002, 0, 0x40000, 0, 0x270000, 0]),
                                          ("key", "enter", [0x280000, 0])):
                result = subprocess.run([vm, "trace-darwin", "hid", control, action, text],
                                        capture_output=True, text=True, timeout=5)
                accepted = []
                try:
                    while True:
                        packet = struct.unpack("=4IQ", listener.recv(256))
                        assert packet[:4] == (0x31464C45, 11, 0, 0), packet
                        accepted.append(packet[-1])
                except BlockingIOError:
                    pass
                assert accepted == reports[:len(accepted)], accepted
                if size == 1024:
                    assert accepted == reports, accepted
                if size == 16:
                    assert not accepted, accepted
                if accepted == reports:
                    assert result.returncode == 0, result
                else:
                    phase = "up" if len(accepted) % 2 else "down"
                    assert result.returncode == 1 and f"keyboard {phase}" in result.stderr, result
                    assert text not in result.stderr


def check(vm):
    with tempfile.TemporaryDirectory(dir="/private/tmp") as folder:
        keyboard(vm, folder)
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
    print("Darwin HID: pointer and keyboard reports and queue rejection passed")


if __name__ == "__main__":
    check(sys.argv[1])
