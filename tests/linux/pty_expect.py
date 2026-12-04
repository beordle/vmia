#!/usr/bin/env python3
"""Runs a command with a new pseudo-terminal as its controlling terminal, as a person at a terminal
runs it (a job of a login shell on it), and drives it with steps:

    pty_expect.py SECONDS STEP... -- COMMAND [ARG...]

    expect:REGEX   waits for output that matches REGEX (Python's re), after what earlier steps saw
    send:TEXT      types TEXT at the terminal, with Python's backslash escapes (send:'\\x03' is ^C)
    sleep:SECONDS  waits

Everything the command wrote goes to stdout, its lines ended by a newline alone. Exits with 0
when every step was done within SECONDS and the command ended with 0; 1 otherwise, naming the
step that was not done on stderr.
"""
import os
import pty
import re
import select
import signal
import sys
import time


def run_as_job(command):
    """In the session leader: runs the command as a login shell runs a foreground job, in a group of
    its own that the terminal's foreground group is. Its group is not orphaned then (the leader is
    in its session), so the host stops it for SIGTSTP. Returns its exit code."""
    job = os.fork()
    if job == 0:
        os.setpgid(0, 0)
        signal.signal(signal.SIGTTOU, signal.SIG_IGN)
        os.tcsetpgrp(0, os.getpid())
        # With the default actions a login shell gives its jobs, whatever this script inherited (a
        # background job of a shell without job control starts with SIGINT and SIGQUIT ignored).
        for default in (signal.SIGINT, signal.SIGQUIT, signal.SIGTSTP, signal.SIGTTIN, signal.SIGTTOU):
            signal.signal(default, signal.SIG_DFL)
        try:
            os.execvp(command[0], command)
        finally:
            os._exit(127)
    try:
        os.setpgid(job, job)
    except OSError:
        pass  # it has run execve already, or ended
    for ignored in (signal.SIGINT, signal.SIGQUIT, signal.SIGTSTP, signal.SIGTTOU):
        signal.signal(ignored, signal.SIG_IGN)
    status = os.waitpid(job, 0)[1]
    code = os.waitstatus_to_exitcode(status)
    return code if code >= 0 else 128 - code


def main():
    limit = float(sys.argv[1])
    separator = sys.argv.index("--")
    steps, command = sys.argv[2:separator], sys.argv[separator + 1:]
    pid, master = pty.fork()  # the child leads a new session, with the replica as its terminal
    if pid == 0:
        os._exit(run_as_job(command))
    deadline = time.monotonic() + limit
    seen = b""
    unread = 0  # where the next expect starts looking

    def read_some(timeout):
        nonlocal seen
        ready, _, _ = select.select([master], [], [], max(0.0, timeout))
        if not ready:
            return True
        try:
            chunk = os.read(master, 4096)
        except OSError:  # EIO: every replica is closed
            return False
        if not chunk:
            return False
        seen += chunk
        sys.stdout.buffer.write(chunk.replace(b"\r\n", b"\n"))  # the terminal's ONLCR undone
        sys.stdout.flush()
        return True

    failed = None
    for step in steps:
        kind, _, argument = step.partition(":")
        if kind == "send":
            os.write(master, argument.encode().decode("unicode_escape").encode("latin-1"))
        elif kind == "sleep":
            end = time.monotonic() + float(argument)
            while time.monotonic() < end and read_some(end - time.monotonic()):
                pass
        elif kind == "expect":
            pattern = re.compile(argument.encode())
            while True:
                found = pattern.search(seen, unread)
                if found:
                    unread = found.end()
                    break
                if time.monotonic() >= deadline or not read_some(deadline - time.monotonic()):
                    failed = step
                    break
        else:
            failed = "unknown step " + step
        if failed:
            break
    # The rest of the output, until the command ends or time is up.
    status = None
    while status is None:
        done, raw = os.waitpid(pid, os.WNOHANG)
        if done:
            status = raw
        elif time.monotonic() >= deadline:
            os.kill(pid, 9)
            status = os.waitpid(pid, 0)[1]
            failed = failed or "the command did not end"
        else:
            read_some(0.05)
    while read_some(0):
        ready, _, _ = select.select([master], [], [], 0)
        if not ready:
            break
    if failed:
        print("pty_expect: not done: " + failed, file=sys.stderr)
    code = os.waitstatus_to_exitcode(status)
    if code:
        print("pty_expect: the command ended with %d" % code, file=sys.stderr)
    sys.exit(1 if failed or code else 0)


if __name__ == "__main__":
    main()
