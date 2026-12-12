"""Socket accounting under the Apple Silicon Linux HV and Darwin Mach-O runners."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def check(vm, tmp):
    tests = Path(__file__).resolve().parents[1]
    root = tmp / "root"
    root.mkdir()
    env = dict(os.environ, VMIA_HOME=str(tmp / "home"))
    run = [vm, "run", "--root", str(root) + ":immutable"]
    hv = [*run, "--engine", "hv", "--debug", "aarch64-4k", "/accounting"]
    cflags = ["-O2", "-Wall", "-Wextra", "-Werror"]
    for fixture in ("android/accounting.c", "android/xtables.c", "net/uplink.c", "net/routing.c",
                    "net/tcp_memory.c", "linux/inet_local.c", "elf-runtime/fixtures/tcp_connect_state.c",
                    "elf-runtime/fixtures/tcp_inq.c", "elf-runtime/fixtures/tcp_queued_bytes.c",
                    "elf-runtime/fixtures/tcp_recvmmsg.c", "elf-runtime/fixtures/tcp_timestamp.c"):
        binary = Path(fixture).stem
        subprocess.run(["zig", "cc", "-target", "aarch64-linux-musl", "-static", *cflags, "-UNDEBUG",
                        tests / fixture, "-o", root / binary], check=True)
        args = ["all"] if binary == "inet_local" else []
        subprocess.run([*hv[:-1], "/" + binary, *args], check=True, env=env, timeout=90)
    subprocess.run(["zig", "cc", "-target", "aarch64-linux-musl", "-static", *cflags,
                    tests / "linux/scope.c", "-o", root / "scope"], check=True)
    subprocess.run([*hv[:-1], "/scope", "--inet-rights"], check=True, env=env, timeout=60)
    trace = tmp / "accounts.vmtrace"
    subprocess.run([*hv[:-1], "--record", trace, hv[-1], "capacity"], check=True, env=env, timeout=30)
    events = json.loads(subprocess.check_output([vm, "trace", "timeline", trace, "--kind", "resource.limit",
                                                 "--json"], env=env, timeout=10))["events"]
    limits = [e for e in events if e["resource"] == "net.accounts"]
    assert [(e["used"], e["capacity"], e["requested"]) for e in limits] == [(2048, 2048, 1)]
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(15)
        with subprocess.Popen([*hv, str(server.getsockname()[1])], env=env) as worker:
            try:
                conn, _ = server.accept()
                with conn:
                    conn.settimeout(10)
                    assert conn.recv(10, socket.MSG_WAITALL) == b"guest-data"
                    conn.sendall(b"vmia-ack")
                if worker.wait(timeout=15):
                    raise RuntimeError("gateway accounting failed")
            finally:
                if worker.poll() is None:
                    worker.kill()
    # Mach-O uses the Darwin syscall dispatcher. No host dylibs or rootfs are needed.
    obj = tmp / "darwin-net.o"
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=13.0", *cflags,
                    "-fno-stack-protector", "-ffreestanding", "-c",
                    tests / "elf-runtime/fixtures/darwin_net_accounting.c", "-o", obj], check=True)
    subprocess.run(["xcrun", "ld", "-arch", "arm64", "-platform_version", "macos", "13.0", "13.0",
                    "-e", "_start", "-static", "-o", root / "darwin-net", obj], check=True)
    subprocess.run([*run, "/darwin-net"], check=True, env=env, timeout=20)
    print("Guest TCP gateway and Darwin NET_RT_IFLIST2 passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as path:
        check(Path(sys.argv[1]).resolve(), Path(path))
