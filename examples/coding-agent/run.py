"""Run a coding task natively, then interrupt it under VMIA on Linux x86-64."""
import argparse
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
FLAGS = ["-ESB", "agent.py"]
TIMEOUT = 90


def make_root(root):
    """Copy the host's trusted CPython and loader into a small guest root."""
    python = Path(sys.executable).resolve()
    (root / "usr/bin").mkdir(parents=True)
    (root / "work").mkdir()
    shutil.copy(python, root / "usr/bin/python3")
    for line in subprocess.check_output(["ldd", python], text=True).splitlines():
        parts = line.split("=>")[-1].split()
        if parts and parts[0].startswith("/"):
            lib = Path(os.path.normpath(parts[0]))
            target = root / lib.relative_to("/")
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(lib, target)

    stdlib = Path(os.__file__).parent
    dest = root / "usr/lib" / stdlib.name
    (dest / "lib-dynload").mkdir(parents=True)
    shutil.copytree(stdlib / "encodings", dest / "encodings",
                    ignore=shutil.ignore_patterns("__pycache__"))
    for file in stdlib.glob("*.py"):
        shutil.copy(file, dest)


def workspace(path):
    path.mkdir(parents=True)
    for name in ("shipping.py", "test_shipping.py"):
        shutil.copy(HERE / "task" / name, path)
    shutil.copy(HERE / "agent.py", path)
    return path


def result(task, lines):
    # The nonce lives in the interpreter, never in the workspace.
    if not lines or not lines[0].startswith("start "):
        raise RuntimeError(f"missing start event: {lines}")
    session = lines[0].removeprefix("start ")
    if len(session) != 24 or lines[-1] != f"done {session}" or lines.count("applied") != 1:
        raise RuntimeError(f"lost session or repeated patch: {lines}")
    return lines[1:-1], (task / "shipping.py").read_bytes()


def native(base, env):
    task = workspace(base / "native")
    (task / "approved").touch()
    (task / "finish").touch()
    output = subprocess.check_output([sys.executable, *FLAGS], cwd=task, env=env,
                                     text=True, timeout=TIMEOUT)
    return result(task, output.splitlines())


def wait_for(process, log, marker):
    deadline = time.monotonic() + TIMEOUT
    while marker not in log.read_text():
        if process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f"did not reach {marker!r} in {log.name}")
        time.sleep(0.02)


def finished(process):
    if process.wait(timeout=TIMEOUT):
        raise subprocess.CalledProcessError(process.returncode, process.args)


def endpoint():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return f"tcp://127.0.0.1:{sock.getsockname()[1]}"


def exercise(vmia, base, env, expected, mode, review):
    live = mode == "migrate"
    directory = base / mode
    task = workspace(directory / "task")
    mount = ["--engine", "shadow", "--egress", "deny", "--root", f"{base}/root:ro",
             "-v", f"{task}:/work:rw"]
    before, after = directory / "before", directory / "after"
    server = directory / "snapshot"
    processes = []

    def start(log, *args):
        print("+ vmia", *args, flush=True)
        with log.open("w") as output:
            proc = subprocess.Popen([vmia, *args], env=env, stdin=subprocess.DEVNULL,
                                    stdout=output, stderr=subprocess.STDOUT if log == server else None)
        processes.append(proc)
        return proc

    try:
        (task / ("approved" if live else "finish")).touch()
        source = start(before, "run", "--name", "source", *mount, "-w", "/work",
                       "/usr/bin/python3", *FLAGS)
        marker = "verified first batch " if live else "proposed "
        wait_for(source, before, marker)
        snapshot = endpoint() if live else directory / "agent.snap"
        save = start(server, "snapshot", "--exit", "source", snapshot)
        if live:
            wait_for(save, server, "postcopy serving")
        else:
            finished(save)
            with snapshot.open("rb") as file:
                if file.read(8) != b"VMIASNAP":
                    raise RuntimeError("missing snapshot header")
        finished(source)
        prefix = before.read_text().splitlines()
        print(*prefix, sep="\n", flush=True)
        at_pause = expected[1] if live else (HERE / "task/shipping.py").read_bytes()
        if not prefix or not prefix[-1].startswith(marker) or (task / "shipping.py").read_bytes() != at_pause:
            raise RuntimeError(f"unexpected state at {mode} boundary")
        if review and not live:
            if input("Source stopped. Approve and restore? [y/N] ").strip().lower() != "y":
                raise SystemExit("Declined. Discarding the checkpoint.")
        (task / ("finish" if live else "approved")).touch()
        lazy = ["--lazy"] if live else []
        finished(start(after, "restore", "--name", "target", *mount, *lazy, snapshot))
        if live:
            finished(save)
        suffix = after.read_text().splitlines()
        print(*suffix, sep="\n", flush=True)
        if result(task, prefix + suffix) != expected:
            raise RuntimeError(f"{mode} differs from native execution")
        print(f"coding-agent {mode}: PASS", flush=True)
    except (OSError, RuntimeError, subprocess.SubprocessError):
        for log in (before, server, after):
            if log.exists():
                print(log.name, log.read_text(errors="replace"), file=sys.stderr)
        raise
    finally:
        if any(proc.poll() is None for proc in processes):
            for name in ("source", "target"):
                try:
                    subprocess.run([vmia, "stop", name], env=env, timeout=3,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                except subprocess.TimeoutExpired:
                    pass
            for proc in processes:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["checkpoint", "migrate", "all"], default="all", nargs="?")
    parser.add_argument("--vmia", default="vmia")
    parser.add_argument("--review", action="store_true", help="ask for approval at the file checkpoint")
    args = parser.parse_args()
    if args.review and args.mode == "migrate":
        parser.error("use checkpoint for manual approval")
    if sys.platform != "linux" or os.uname().machine != "x86_64":
        parser.error("requires Linux x86-64")
    vmia = shutil.which(args.vmia)
    if not vmia:
        parser.error("pass --vmia /path/to/vmia")
    with tempfile.TemporaryDirectory(prefix="vmia-agent.", dir="/tmp") as tmp:
        base = Path(tmp)
        env = {"PATH": os.defpath, "HOME": tmp, "LANG": "C", "VMIA_HOME": f"{tmp}/state"}
        expected = native(base, env)
        make_root(base / "root")
        modes = ("checkpoint", "migrate") if args.mode == "all" else (args.mode,)
        for mode in modes:
            exercise(vmia, base, env, expected, mode, args.review)


if __name__ == "__main__":
    main()
