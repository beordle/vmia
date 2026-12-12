"""Test a running ReDroid instance via Android's own Bionic, netd and toybox nc."""
import argparse
import socket
import subprocess
import time


def check(vm, instance):
    prefix = [vm, "exec", instance]
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(0.25)
        port = server.getsockname()[1]
        command = f"echo vmia-test | /system/bin/nc -4 -w 8 -W 5 10.0.2.2 {port}"
        with subprocess.Popen([*prefix, "/system/bin/sh", "-c", command], stdout=subprocess.PIPE) as worker:
            try:
                deadline = time.monotonic() + 15
                while True:
                    try:
                        conn, _ = server.accept()
                        break
                    except socket.timeout:
                        if worker.poll() is not None:
                            raise RuntimeError(f"guest nc exited before connecting (status {worker.returncode})")
                        if time.monotonic() >= deadline:
                            raise TimeoutError("guest did not connect to the gateway")
                with conn:
                    conn.settimeout(5)
                    sent = conn.recv(10, socket.MSG_WAITALL)
                    if sent != b"vmia-test\n":
                        raise RuntimeError(f"unexpected guest request {sent!r}")
                    conn.sendall(b"vmia-ack")
                reply, _ = worker.communicate(timeout=10)
                if worker.returncode or reply != b"vmia-ack":
                    raise RuntimeError(f"guest nc status {worker.returncode}, reply {reply!r}")
            finally:
                if worker.poll() is None:
                    worker.kill()
    print("Android nc via 10.0.2.2 passed (10 bytes sent, 8 received)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vm")
    parser.add_argument("--instance", default="redroid")
    args = parser.parse_args()
    check(args.vm, args.instance)
