#!/usr/bin/env python3
"""Minimal GDB-RSP smoke verifier for `vmia run --debug gdb=PORT` across engines."""
import socket
import subprocess
import sys
import time


def rsp_send(sock: socket.socket, payload: str) -> str:
    ck = sum(payload.encode()) & 0xFF
    sock.sendall(f"${payload}#{ck:02x}".encode())
    buf = b""
    while True:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
        if b"#" in buf:
            idx = buf.index(b"#")
            if len(buf) >= idx + 3:
                sock.sendall(b"+")
                start = buf.index(b"$") + 1
                return buf[start:idx].decode(errors="replace")
    return buf.decode(errors="replace")


def main() -> int:
    if len(sys.argv) < 3:
        sys.stderr.write("usage: test_gdb_rsp.py PORT CMD [ARG...]\n")
        return 2
    port = int(sys.argv[1])
    cmd = sys.argv[2:]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    sock = None
    for _ in range(80):
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            break
        except OSError:
            time.sleep(0.05)
    if sock is None:
        out, err = proc.communicate(timeout=2)
        sys.stderr.write(f"failed to connect to gdb-rsp port {port}: {err.decode(errors='replace')}\n")
        return 1
    rsp_send(sock, "qSupported")
    stop = rsp_send(sock, "?")
    regs1 = rsp_send(sock, "g")
    step = rsp_send(sock, "s")
    regs2 = rsp_send(sock, "g")
    sock.sendall(b"$c#63")
    out, err = proc.communicate(timeout=5)
    sock.close()
    if not stop.startswith("T05") or not step.startswith("T05"):
        sys.stderr.write(f"unexpected stop replies: stop={stop!r} step={step!r}\n")
        return 1
    if not regs1 or regs1 == regs2:
        sys.stderr.write("registers did not advance after single-step\n")
        return 1
    if proc.returncode != 0 or out.decode(errors="replace").strip() != "3.21.3":
        sys.stderr.write(f"guest failed: rc={proc.returncode} out={out!r} err={err!r}\n")
        return 1
    print(f"GDB_RSP_OK port={port} regs_hex={len(regs1)} stop={stop} step={step}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
