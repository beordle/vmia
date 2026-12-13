"""Cross-host acceptance. TLS connects only the two jobs in one workflow attempt.

Windows dials out. Each connection carries one fixed handoff operation, never
a command line. The Linux controller remains the only owner of the journal.
"""
import contextlib
import ipaddress
import json
import os
from pathlib import Path
import shlex
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

sys.path.insert(0, str(Path(__file__).resolve().parent))  # also for isolated Windows Python
PUBLIC = Path("public").absolute()
PACK = PUBLIC / "guest.pack"
TOOL = PUBLIC / "handoff.py"


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def identity(side, directory, openssl):
    home = Path(directory)
    dest = home / "public" if side == "linux" else home
    os.umask(0o077)
    subprocess.run([openssl, "req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-x509", "-nodes", "-days", "1", "-subj", "/CN=vmia-" + side,
                    "-addext", "subjectAltName=DNS:vmia-" + side, "-keyout", home / "key.pem",
                    "-out", dest / (side + ".crt")], check=True)
    if side == "linux":
        addresses = subprocess.check_output(["hostname", "-I"], text=True).split()
        private = [ipaddress.ip_network(net) for net in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")]
        # Prefer the interface the runner uses for the Actions service,
        # not a container bridge. UDP connect here only asks for a route.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
            route.connect(("github.com", 443))
            host = route.getsockname()[0]
        check(host in addresses and any(ipaddress.ip_address(host) in net for net in private),
              "live acceptance needs a private runner interface")
        with socket.socket() as listener:
            # Match accept() when a preceding test has sockets in TIME_WAIT.
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.bind((host, 47961))
            listener.listen(1)
            (dest / "address.json").write_text(json.dumps(listener.getsockname()))


def tls(server):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if server else ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.verify_mode = ssl.CERT_REQUIRED
    ctx.load_verify_locations(str(PUBLIC / ("windows.crt" if server else "linux.crt")))
    ctx.load_cert_chain(str(PUBLIC / "linux.crt" if server else "windows.crt"), "key.pem")
    return ctx


@contextlib.contextmanager
def listener():
    with socket.socket() as server:
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(address())
        server.listen(1)
        yield server


@contextlib.contextmanager
def warm_listener():
    # A single pending TCP connection can queue while the guest runs. Pass
    # only the listener to each short-lived Linux wrapper. Every operation
    # still accepts its own connection and verifies its own TLS peer.
    with tempfile.TemporaryDirectory(dir="/tmp") as work, listener() as server, \
            socket.socket(socket.AF_UNIX) as local:
        path = str(Path(work) / "listener")
        local.bind(path)
        local.listen(1)
        done = threading.Event()

        def share():
            while True:
                client, _ = local.accept()
                with client:
                    if done.is_set():
                        return
                    with contextlib.suppress(BrokenPipeError, ConnectionResetError):
                        socket.send_fds(client, [b"L"], [server.fileno()])

        thread = threading.Thread(target=share, daemon=True)
        thread.start()
        try:
            yield path
        finally:
            done.set()
            with socket.socket(socket.AF_UNIX) as wake:
                wake.connect(path)
            thread.join()


@contextlib.contextmanager
def borrow_listener(path):
    if not path:
        with listener() as server:
            yield server
        return
    with socket.socket(socket.AF_UNIX) as local:
        local.connect(path)
        tag, fds, _, _ = socket.recv_fds(local, 1, 1)
        check(tag == b"L" and len(fds) == 1, "no paired listener")
    with socket.socket(fileno=fds[0]) as server:
        yield server


@contextlib.contextmanager
def accept(timeout=60, path=None):
    context = tls(True)
    with borrow_listener(path) as server:
        server.settimeout(timeout)
        conn, _ = server.accept()
    with conn:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        conn.settimeout(120)
        with context.wrap_socket(conn, server_side=True) as secured:
            with secured.makefile("rwb") as stream:
                yield stream


def address():
    return tuple(json.loads((PUBLIC / "address.json").read_text()))


def send(stream, data):
    stream.write(data)
    stream.flush()


def relay(src, dst, dense_mib=0):
    import handoff
    header = src.readline(160)
    check(len(header.split()) == 4, "peer did not supply a snapshot header")
    _, size, _, encoding = header.split()
    if dense_mib:
        check(encoding == b"delta64" and int(size) < (dense_mib << 20) // 10,
              "dense return did not reuse unchanged pages")
    print("handoff payload", int(size), encoding.decode("ascii"), file=sys.stderr, flush=True)
    offered = time.monotonic_ns()
    send(dst, header)
    handoff.copy_cut(src, dst, int(size))
    dst.flush()
    return offered


def endpoint(action, path=None):
    # Invoked via handoff.py --to. Forward only the protocol's known messages.
    src, dst = sys.stdin.buffer, sys.stdout.buffer
    start = time.monotonic_ns()
    with accept(150 if action == "ping" else 60, path) as peer:
        connected = time.monotonic_ns()
        if action == "ping":
            send(peer, b"ping\n")
            check(peer.readline() == b"READY\n", "paired runner not ready")
            print("Private TLS channel ready", flush=True)
            return 0
        if action == "stop":
            send(peer, b"stop\n")
            check(peer.readline() == b"STOPPED\n", "endpoint did not stop")
            return 0
        if action == "send":
            send(peer, b"send\n")
            request = src.readline(128)
            if not request:
                return 1
            requested = time.monotonic_ns()
            send(peer, request)
            if Path("mode").read_text() == "source-drop":
                # A whole cut proves the remote source is frozen. Disconnect
                # before the authority receives it or sends a retirement.
                with open(os.devnull, "wb") as sink:
                    relay(peer, sink)
                Path("fault").write_text("source-drop")
                return 1
            dense_mib = {"memory-128": 128, "memory-1024-dense": 1024}.get(Path("mode").read_text(), 0)
            offered = relay(peer, dst, dense_mib)
            print("handoff return", json.dumps({
                "connect_ms": (connected - start) // 1000000,
                "wait_request_ms": (requested - connected) // 1000000,
                "offer_ms": (offered - requested) // 1000000,
                "relay_ms": (time.monotonic_ns() - offered) // 1000000,
            }), file=sys.stderr, flush=True)
            if src.read(1) != b"C":
                return 1
            command = time.monotonic_ns()
            send(peer, b"C")
            check(peer.readline() == b"RETIRED\n", "lost retirement response")
            print("handoff accepted", command, time.monotonic_ns(), file=sys.stderr, flush=True)
            return 0
        check(action == "receive", "unsupported request")
        mode = Path("mode").read_text()
        send(peer, (mode + "\n").encode())
        send(peer, src.readline(32))
        frame = peer.readline(80)
        check(frame.startswith(b"PINNED "), "Windows pack pin failed")
        send(dst, frame)
        if not src.peek(1):
            return 1
        incoming = time.monotonic_ns()
        relay(src, peer)
        relayed = time.monotonic_ns()
        ready = peer.readline()
        print("handoff link", json.dumps({
            "connect_ms": (connected - start) // 1000000,
            "relay_ms": (relayed - incoming) // 1000000,
            "reply_ms": (time.monotonic_ns() - relayed) // 1000000,
        }), file=sys.stderr, flush=True)
        if mode == "crash":
            check(ready == b"CRASHED\n", "target crash not confirmed")
            Path("fault").write_text(mode)
            return 1
        check(ready == b"READY\n", "Windows restore failed")
        if mode == "drop":
            Path("fault").write_text(mode)
            return 1  # lose this connection while all destination threads are parked
        send(dst, b"READY\n")
        if src.read(1) != b"G":
            return 1
        send(peer, b"G")
        while True:
            length, = struct.unpack("!i", peer.read(4))
            if length <= 0:
                print("handoff remote-exit", time.monotonic_ns(), file=sys.stderr, flush=True)
                return -length
            check(length <= 65536, "oversized output")
            data = peer.read(length)
            check(len(data) == length, "truncated output")
            send(dst, data)


def advance(vmia, owner, phase, env=None):
    # Only the newly active host advances the guest. The marker command is fixed.
    subprocess.run([vmia, "exec", owner, "/bin/busybox", "touch", f"/stage-{phase}"],
                   env=env, stdin=subprocess.DEVNULL, check=True, timeout=30)


def serve(peer, mode):
    import handoff
    cache = Path("active-bases").absolute()
    if mode == "send":
        # Already inside the authenticated endpoint. Use the same one-shot
        # operation as the CLI without launching another interpreter or relay.
        if handoff.send_cut(peer, peer, PUBLIC / "vmia.exe", cache, timings=True):
            send(peer, b"RETIRED\n")
        return
    workload = mode.startswith("work-")
    check(not workload or not windows_session_zero(), "development workloads require an interactive Windows runner")
    mode = mode.removeprefix("work-")
    cmd = [sys.executable, TOOL, "receive", "--vmia", PUBLIC / "vmia.exe",
           "--cache", cache, "--timings", "--root", PACK]
    if windows_session_zero():
        # The shared service runner has no interactive AppContainer desktop. Only the
        # fixed counter fixture is selected for this path by the Linux controller.
        cmd += ["--sandbox", "none"]
    if mode == "lazy":
        cmd.append("--lazy")
    with handoff.child(cmd) as worker:
        owner = peer.readline(32)
        send(worker.stdin, owner)
        send(peer, handoff.pinned(worker))
        if not peer.peek(1):
            return
        relay(peer, worker.stdin)
        handoff.expect(worker.stdout, b"READY\n")
        if mode == "crash":
            worker.kill()
            worker.wait(timeout=10)
            check(not worker.stdout.read(), "standby emitted guest output before crash")
            print("Windows: target agent killed before grant", flush=True)
            send(peer, b"CRASHED\n")
            return
        send(peer, b"READY\n")
        if peer.read(1) != b"G":
            worker.stdin.close()
            check(worker.wait(timeout=15) and not worker.stdout.read(), "disconnected target ran")
            print("Windows: disconnected standby discarded", flush=True)
            return
        send(worker.stdin, b"G")
        worker.stdin.close()
        while True:
            data = worker.stdout.read1(65536)
            if not data:
                break
            send(peer, struct.pack("!i", len(data)) + data)
            if workload:
                advance(PUBLIC / "vmia.exe", owner.decode("ascii").strip(), 1)
                workload = False
        eof = time.perf_counter_ns()
        status = worker.wait(timeout=15)
        print("handoff agent-exit", eof, time.perf_counter_ns(), file=sys.stderr, flush=True)
        if status:
            print("Windows: running guest exited with status", status, flush=True)
        send(peer, struct.pack("!i", -int(status != 0)))


def windows():
    ctx = tls(False)
    errors = []
    workers = []

    def session(sock, mode):
        try:
            with sock, sock.makefile("rwb") as stream:
                serve(stream, mode)
        except Exception as exc:
            traceback.print_exc()
            errors.append(str(exc))

    os.environ["VMIA_HOME"] = str(Path("state").absolute())
    deadline = time.monotonic() + 180
    last_error = None
    while time.monotonic() < deadline:
        try:
            raw = socket.create_connection(address(), timeout=4)
        except OSError as error:
            last_error = error
            time.sleep(0.2)
            continue
        deadline = time.monotonic() + 180
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        raw.settimeout(120)
        sock = ctx.wrap_socket(raw, server_hostname="vmia-linux")
        with sock.makefile("rb", buffering=0) as stream:
            # Read only the operation, leaving the offer for the connection worker.
            mode = stream.readline(24).decode().strip()
        if mode == "ping":
            with sock:
                sock.sendall(b"READY\n")
            print("Windows agent connected", flush=True)
            continue
        check(mode in ("stop", "send", "crash", "drop", "eager", "lazy", "work-eager", "work-lazy"),
              "unknown operation")
        print("Windows endpoint", mode, flush=True)
        if mode == "stop":
            for worker in workers:
                worker.join(15)
                check(not worker.is_alive(), "agent did not exit")
            with sock:
                sock.sendall(b"STOPPED\n")
            check(not errors, errors)
            return
        thread = threading.Thread(target=session, args=(sock, mode), daemon=True)
        thread.start()
        workers.append(thread)
    raise RuntimeError("timed out waiting for a controller request") from last_error


def windows_session_zero():
    import ctypes
    session = ctypes.c_ulong()
    if not ctypes.windll.kernel32.ProcessIdToSessionId(os.getpid(), ctypes.byref(session)):
        raise OSError("cannot determine Windows session")
    return session.value == 0


def exercise(root, program, mode, failovers, recover, measure_bytes, listener_path, workload=None):
    import handoff
    store = root / "ledger"
    vmia = Path("linux/vmia").absolute()
    base = ["--store", store, "--vmia", vmia, "--root", PACK]
    tool = [sys.executable, TOOL]
    wrapper = root / "endpoint"
    wrapper.write_text("#!/bin/sh\nexec " + shlex.join([sys.executable, str(Path(__file__).resolve()), "endpoint"]) +
                       ' "$1" ' + shlex.quote(listener_path) + '\n')
    wrapper.chmod(0o700)
    move = [*tool, "move", *base, "--timings", "--revision", "0", "--to", wrapper]
    env = dict(os.environ, VMIA_HOME=str(root / "home"))

    with contextlib.ExitStack() as stack:
        def launch(cmd):
            p = subprocess.Popen(cmd, stdout=subprocess.PIPE, env=env)
            stack.enter_context(p)
            stack.callback(lambda: p.kill() if p.poll() is None else None)
            return p

        def line(p):
            data = p.stdout.readline()
            if not data:
                raise RuntimeError(f"guest stopped early (exit={p.wait(timeout=15)})")
            return data.strip()

        src = launch([*tool, "run", *base, "--cpu", "x86-64-v2", "--", *program])
        log = [line(src)]
        if workload:
            expected = Path(workload + ".expected").read_bytes().splitlines()
            check(len(expected) == 3 and log == expected[:1], f"native phase 0 mismatch: {log}")
        authority = handoff.Authority(store)
        stack.callback(authority.db.close)
        for failure in failovers:
            Path("mode").write_text(failure)
            failed = subprocess.run(move, env=env, stdout=subprocess.PIPE, timeout=110)
            check(failed.returncode and not failed.stdout, "unexpected grant")
            check(Path("fault").read_text() == failure, "did not reach injection point")
            authority.check(0, "active")
            log.append(line(src))
            print(f"{failure}: source continued at {log[-1].decode()}", flush=True)

        def transfer(before, cmd, label, restore_mode, restart=False):
            log.append(line(before))
            start = time.monotonic()
            last = start
            if restart:
                cmd = [sys.executable, PUBLIC / "crash_after_commit.py", PUBLIC, *cmd[2:]]
            after = launch(cmd)
            for entry in before.stdout:
                last = time.monotonic()
                log.append(entry.strip())
                if workload and after.poll() not in (None, 0):
                    # A rejected move leaves a healthy source ticking until
                    # the next stage marker, which cannot arrive on failure.
                    head = authority.head()
                    if not head["endpoint"]:
                        subprocess.run([vmia, "stop", head["owner"]], env=env, timeout=10)
                    raise RuntimeError(f"{label} failed while the source was still running")
            check(before.wait(timeout=110) == 0, "source did not retire")
            if restart:
                check(after.wait(timeout=30) == 77 and not after.stdout.read(), "missed controller crash")
                status = json.loads(subprocess.check_output([*tool, "status", "--store", store], env=env))
                check(status["phase"] == "committed", "lost transfer decision")
                resume = [*tool, "resume", *base, "--attempt", status["last_attempt"]]
                after = launch(resume)
            try:
                first = line(after)
            except RuntimeError as exc:
                raise RuntimeError(f"{label} ({restore_mode}) before first output, last={log[-1][:80]!r}: {exc}") from exc
            now = time.monotonic()
            log.append(first)
            print(f"{label}: request to first output {(now-start)*1000:.0f} ms, "
                  f"output gap {(now-last)*1000:.0f} ms, {(log[-2], first)}", flush=True)
            if restart:
                replay = subprocess.run(resume, env=env, capture_output=True, timeout=15)
                check(replay.returncode and b"unspent" in replay.stderr and not replay.stdout, "grant replay")
                print("PASS controller restarted after commit, grant replay denied", flush=True)
            return after

        Path("mode").write_text("work-" + mode if workload else mode)
        mid = transfer(src, move, "Linux -> Windows", mode)
        authority.check(1, "active")
        if workload:
            while log[-1].startswith(b"tick "):
                log.append(line(mid))
            check(log[-1] == expected[1], f"Windows phase 1 mismatch: {log[-1]}")
        back = [*tool, "move", *base, "--timings", "--revision", "1"]
        if workload == "build":
            # Only the Linux receiver writes diagnostics. Guest stdout is the workload protocol.
            back.append("--shadow-faults")
        if mode == "eager":
            back.append("--lazy")
        if recover:
            Path("mode").write_text("source-drop")
            failed = subprocess.run(back, env=env, capture_output=True, timeout=110)
            check(failed.returncode and not failed.stdout and Path("fault").read_text() == "source-drop",
                  "source link failure did not interrupt handoff")
            authority.check(1, "active")
            log.append(line(mid))
            print("Windows: continued after source link loss", flush=True)
            Path("mode").write_text(mode)
        if workload:
            Path("mode").write_text(workload)
        try:
            dst = transfer(mid, back, "Windows -> Linux", "lazy" if "--lazy" in back else "eager", recover)
            if workload:
                advance(vmia, authority.check(2, "active")["owner"], 2, env)
            log.extend(dst.stdout.read().splitlines())
            status = dst.wait(timeout=30)
            check(status == 0, f"return failed (exit={status})")
            authority.check(2, "finished")
        except Exception:
            if workload == "build":
                with contextlib.suppress(Exception):
                    report_return_failure(authority, log, mode)
            raise
        if workload:
            phases = [x for x in log if not x.startswith(b"tick ")]
            ticks = [x for x in log if x.startswith(b"tick ")]
            check(phases == expected, f"native reference mismatch: {phases} != {expected}")
            check(ticks == [f"tick {i}".encode() for i in range(1, len(ticks) + 1)], "discontinuous guest")
            for revision in (0, 1):
                rows = authority.db.execute("SELECT attempt FROM receipt WHERE base=?", (revision,)).fetchall()
                check(len(rows) == 1, "unexpected retry")
                cut = authority.receipt(rows[0][0])
                check(cut["phase"] == "granted" and authority.retired(cut), "missing grant or exit witness")
            print("PASS workload", workload, mode, len(ticks), "ticks", phases, flush=True)
        elif "--fork" in program:
            check(log == [f"tick {i}".encode() for i in range(1, 13)] + [b"DONE"], log)
            print("PASS fork, dup, independent opens, shared cursors and flags", flush=True)
        else:
            writes = 180 if program[-1] == "dense" else 60
            check(log == [str(i).encode() for i in range(1, writes + 1)] + [b"VERIFIED"], log)
            label = "page provenance" if "-c" in program else program
            print("PASS", label, writes, "ordered writes and readback, revisions 0->1->2", flush=True)
            if measure_bytes and program[0] == "/usr/bin/node" and writes == 60:
                import handoff_bytes
                handoff_bytes.measure(store, authority, PACK, "codec.so", mode)


def report_return_failure(authority, log, mode):
    # The temporary ledger is about to disappear. Keep identifiers and hashes, never guest pages.
    head = authority.head()
    cuts = [dict(row) for row in authority.db.execute(
        "SELECT base, attempt, phase, snapshot, EXISTS(SELECT 1 FROM retired r "
        "WHERE r.attempt=receipt.attempt AND r.owner=receipt.source) AS retired FROM receipt ORDER BY base")]
    print("Node return failure", json.dumps({
        "restore": "lazy" if mode == "eager" else "eager", "revision": head["revision"],
        "phase": head["phase"], "owner": head["owner"], "pack": head["pack"], "cuts": cuts,
        "last": [line[:120].decode("ascii", "replace") for line in log[-3:]],
    }), file=sys.stderr, flush=True)


def test(listener_path, measure_bytes=False, soak=False, workloads=False, node_return_soak=False, counter_only=False):
    python = ["/usr/bin/python3", "-B", "/live_writer.py"]
    node = ["/usr/bin/node", "/live_writer.js"]
    # Pass the probe as source so the measured root pack stays unchanged.
    pages = ["/usr/bin/python3", "-B", "-c", (PUBLIC / "live_pages.py").read_text()]
    # Repeat the multithreaded workload in both directions. Each run has an
    # independent store. A subsequent pass can never mask a failed transfer.
    cases = [(python, "lazy", ["drop", "crash"], False),
             (node, "eager", [], False), (node, "lazy", [], False),
             (node, "eager", [], False), (node, "lazy", [], False),
             (python, "eager", [], True),
             (pages, "eager", [], False), (pages, "lazy", [], True),
             (["/usr/bin/counter", "--fork", "--shared-image"], "lazy", [], False)]
    # Sample the output gap at a shorter interval without replacing the
    # original writer or changing the offline size experiment.
    for mode in ("eager", "lazy", "eager", "lazy"):
        cases.append(([*node, "dense"], mode, [], False))
    if workloads and not (measure_bytes or soak):
        cases.clear()
    cases = [(*case, None) for case in cases]
    if workloads:
        programs = {"project": ["/usr/bin/python3", "-B", "/live_project.py", "/src"],
                    "build": ["/usr/bin/node", "/live_build.mjs", "/src"]}
        for n in (32, 128, 1024, "1024-dense"):
            programs[f"memory-{n}"] = ["/usr/bin/live_memory", str(n)]
        for name, program in programs.items():
            for mode in ("eager", "lazy"):
                cases.append((program, mode, [], False, name))
    if node_return_soak:
        # The original exit 139 was on the lazy Linux return, after an eager Windows restore.
        cases = [(["/usr/bin/node", "/live_build.mjs", "/src"], "eager", [], False, "build")] * 100
    if counter_only:
        check(not (workloads or node_return_soak or measure_bytes),
              "development workloads and memory measurements require an interactive Windows runner")
        counter = ["/usr/bin/counter", "--fork", "--shared-image"]
        cases = [(counter, "eager", ["drop", "crash"], False, None),
                 (counter, "lazy", [], False, None)]
    failures = []
    try:
        if soak:
            subprocess.run([sys.executable, PUBLIC / "handoff_soak.py", "linux/vmia", PACK, "--cpu", "x86-64-v2",
                            "--remote", "--listener", listener_path], check=True, timeout=900)
        for number, (program, mode, faults, recover, workload) in enumerate(cases, 1):
            print("Live handoff", f"{number}/{len(cases)}", program[:3] if "-c" in program else program, "outbound", mode,
                  "return", "lazy" if mode == "eager" else "eager", flush=True)
            try:
                with tempfile.TemporaryDirectory(dir="/tmp") as work:
                    exercise(Path(work), program, mode, faults, recover, measure_bytes, listener_path, workload)
            except Exception:
                traceback.print_exc()
                failures.append((number, program, mode, recover))
    finally:
        endpoint("stop", listener_path)
    if node_return_soak:
        print("Node return soak", json.dumps({"rounds": len(cases), "passed": len(cases) - len(failures),
                                             "failed_rounds": [item[0] for item in failures]}), flush=True)
    check(not failures, failures)


if __name__ == "__main__":
    action = sys.argv[1]
    if action == "identity":
        identity(*sys.argv[2:])
    elif action == "windows":
        windows()
    elif action == "endpoint":
        sys.exit(endpoint(*sys.argv[2:]))
    elif action == "test":
        with warm_listener() as path:
            test(path, "--measure-bytes" in sys.argv[2:], "--soak" in sys.argv[2:], "--workloads" in sys.argv[2:],
                 "--node-return-soak" in sys.argv[2:], "--counter-only" in sys.argv[2:])
