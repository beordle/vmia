import errno
import os
import pty
import re
import select
import signal
import sys
import time


def read_until(fd, marker):
    output = bytearray()
    deadline = time.monotonic() + 12
    while marker not in output:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
            raise AssertionError(f"Timed out waiting for {marker!r}: {output!r}")
        try:
            chunk = os.read(fd, 4096)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            chunk = b""
        if not chunk:
            raise AssertionError(f"Shell exited before {marker!r}: {output!r}")
        output.extend(chunk)
    return bytes(output)


def check_terminal(vmia):
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(os.path.abspath(vmia), [vmia])

    status = None
    try:
        assert b"can't access tty" not in read_until(fd, b"# ")
        os.write(fd, b'set -o; printf "VMIA_%s\\n" tty > /dev/tty; sleep 1 & fg %1 && printf "VMIA_%s\\n" fg\n')
        output = read_until(fd, b"VMIA_fg\r\n")
        assert b"VMIA_tty\r\n" in output, output
        assert re.search(rb"^monitor\s+on\r?$", output, re.MULTILINE), output

        os.write(fd, b"/bin/sh -c 'printf \"VMIA_%s\\n\" ready; exec sleep 30'\n")
        read_until(fd, b"VMIA_ready\r\n")
        os.write(fd, b"\x03")
        read_until(fd, b"# ")
        os.write(fd, b'printf "VMIA_status_%s\\n" "$?"; exit 37\n')
        read_until(fd, b"VMIA_status_130\r\n")
        status = os.waitpid(pid, 0)[1]
    finally:
        os.close(fd)
        if status is None:
            try:
                os.killpg(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            os.waitpid(pid, 0)
    assert os.waitstatus_to_exitcode(status) == 37
    print("Interactive desktop shell: controlling TTY, fg, and Ctrl+C passed")


if __name__ == "__main__":
    check_terminal(sys.argv[1])
