#!/usr/bin/env python3
"""Plays the far end of a serial line: a new pseudo-terminal's replica is the line, and this script
is the device on it.

    serial_pty.py COMMAND [ARG...]

Every ARG that is {} becomes the replica's path. The command is told nothing else; the shell
script it runs talks to the line: it writes "ping" and a newline, and this script answers "pong"
and a newline once it has read that. Everything the command wrote goes to stdout; exits with the
command's status, or 1 when the line saw no ping within 30 seconds.
"""
import os
import select
import subprocess
import sys
import time

master, replica = os.openpty()
path = os.ttyname(replica)
command = [path if word == "{}" else word for word in sys.argv[1:]]
process = subprocess.Popen(command, stdin=subprocess.DEVNULL)
seen = b""
deadline = time.time() + 30
while b"ping\n" not in seen.replace(b"\r", b"") and time.time() < deadline and process.poll() is None:
    ready, _, _ = select.select([master], [], [], 0.2)
    if ready:
        seen += os.read(master, 256)
if b"ping\n" not in seen.replace(b"\r", b""):
    process.kill()
    process.wait()
    sys.stderr.write("serial_pty: the line saw no ping, only %r\n" % seen)
    sys.exit(1)
os.write(master, b"pong\n")
try:
    sys.exit(process.wait(timeout=30))
except subprocess.TimeoutExpired:
    process.kill()
    sys.stderr.write("serial_pty: the command did not end after the pong\n")
    sys.exit(1)
