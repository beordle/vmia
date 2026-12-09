#!/usr/bin/env python3
"""
Portable QEMU Alpine Linux snapshot runner for x86_64 and aarch64.

Usage:
  python3 tests/matrix/qemu_linux.py prepare <x86_64|aarch64> [--cache-dir DIR]
  python3 tests/matrix/qemu_linux.py run <x86_64|aarch64> [--cache-dir DIR] [--timeout SEC] -- <command...>

Design:
  1. Downloads official Alpine 3.21 netboot vmlinuz-virt, initramfs-virt, and modloop-virt.
  2. Concatenates a tiny /init cpio overlay that:
     - installs busybox applets, mounts /proc, /sys, /dev, /dev/pts, /tmp
     - mounts modloop-virt (/dev/vdb) at /lib/modules via squashfs
     - loads 9pnet_virtio + 9p and mounts the host workspace live at /mnt/repo (cache=none)
     - loads snd-dummy if available (for ALSA --audio tests)
     - prints VMIA_QEMU_READY and enters a line-oriented command runner on /dev/ttyS0 (or ttyAMA0)
  3. Saves an internal QEMU VM snapshot (`savevm ready`) to snap.qcow2.
  4. Subsequent `run` calls boot with `-loadvm ready -snapshot` (~1s!) and execute commands
     against the live host repo at /mnt/repo with zero stale page cache.
"""

import argparse
import base64
import gzip
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

ALPINE_VER = "v3.21"
SNAP_NAME = "ready"
READY_MARKER = "VMIA_QEMU_READY"
DONE_PREFIX = "VMIA_QEMU_EXIT:"

INIT_SCRIPT = r"""#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
/bin/busybox mkdir -p /proc /sys /dev /dev/pts /tmp /mnt/repo /lib/modloop /lib/modules /run /root
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /dev/shm
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /dev/shm

modprobe virtio_pci 2>/dev/null || true
modprobe virtio_mmio 2>/dev/null || true
modprobe virtio_blk 2>/dev/null || true
modprobe squashfs 2>/dev/null || true

# Wait briefly for /dev/vdb (modloop-virt)
i=0
while [ ! -b /dev/vdb ] && [ "$i" -lt 40 ]; do
    sleep 0.05
    i=$((i + 1))
done
if [ -b /dev/vdb ]; then
    mount -t squashfs -o ro /dev/vdb /lib/modloop 2>/dev/null || true
    if [ -d /lib/modloop/modules ]; then
        mount --bind /lib/modloop/modules /lib/modules 2>/dev/null || true
    else
        mount --bind /lib/modloop /lib/modules 2>/dev/null || true
    fi
fi

modprobe 9pnet_virtio 2>/dev/null || true
modprobe 9p 2>/dev/null || true
modprobe snd-dummy 2>/dev/null || true

# Configure loopback interface for local socket / GDB-RSP tests
ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up 2>/dev/null || true

# Disable terminal echo on console so command lines don't clutter output
stty -echo raw 2>/dev/null || true

# Note: mount 9p lazily after savevm because QEMU disables savevm while a 9p share is mounted.
echo "VMIA_QEMU_READY"
while IFS= read -r cmd; do
    [ -z "$cmd" ] && continue
    if [ "$cmd" = "__VMIA_QUIT__" ]; then
        poweroff -f
    fi
    if [ ! -e /mnt/repo/moon.yml ]; then
        mount -t 9p -o trans=virtio,version=9p2000.L,cache=none,msize=1048576 hostrepo /mnt/repo 2>/dev/null || true
    fi
    if [ ! -e /dev/snd/pcmC0D0p ]; then
        modprobe virtio_snd 2>/dev/null || true
        i=0; while [ ! -e /dev/snd/pcmC0D0p ] && [ "$i" -lt 20 ]; do sleep 0.05; i=$((i + 1)); done
    fi
    cd /mnt/repo 2>/dev/null || true
    sh -c "$cmd" 2>&1
    rc=$?
    printf '\nVMIA_QEMU_EXIT:%d\n' "$rc"
done
"""


def download(url: str, dest: Path) -> None:
    if dest.exists() and dest.stat().st_size > 0:
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(".part")
    print(f"[qemu] downloading {url} -> {dest}", file=sys.stderr, flush=True)
    urllib.request.urlretrieve(url, tmp)
    tmp.replace(dest)


def build_initrd(base_initrd: Path, out_initrd: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="vmia-initrd-") as td:
        init_path = Path(td) / "init"
        init_path.write_text(INIT_SCRIPT, encoding="utf-8")
        init_path.chmod(0o755)
        cpio_proc = subprocess.run(
            ["cpio", "-o", "-H", "newc"],
            input=b"init\n",
            cwd=td,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        overlay = gzip.compress(cpio_proc.stdout, compresslevel=9)
    with open(out_initrd, "wb") as out:
        with open(base_initrd, "rb") as base:
            shutil.copyfileobj(base, out)
        out.write(overlay)


def qemu_base_cmd(arch: str, cache_dir: Path, snap_img: Path, repo_root: Path, serial_sock: Path, mon_sock: Path, load_snap: bool, with_audio: bool = False) -> list[str]:
    vmlinuz = cache_dir / "vmlinuz-virt"
    initrd = cache_dir / "initrd-vmia.img"
    modloop = cache_dir / "modloop-virt"

    if arch == "x86_64":
        cmd = [
            "qemu-system-x86_64",
            "-machine", "pc",
            "-cpu", "Haswell",
            "-m", "1024M",
            "-smp", "2",
            "-append", "console=ttyS0 quiet rdinit=/init",
        ]
    elif arch == "aarch64":
        accel = "hvf" if sys.platform == "darwin" and os.uname().machine == "arm64" else "tcg"
        cpu = "host" if accel == "hvf" else "max"
        cmd = [
            "qemu-system-aarch64",
            "-machine", f"virt,accel={accel}",
            "-cpu", cpu,
            "-m", "1024M",
            "-smp", "2",
            "-append", "console=ttyAMA0 quiet rdinit=/init",
        ]
    else:
        raise ValueError(f"unsupported arch: {arch}")

    cmd += [
        "-nographic",
        "-no-reboot",
        "-kernel", str(vmlinuz),
        "-initrd", str(initrd),
        "-drive", f"file={snap_img},format=qcow2,if=virtio",
        "-drive", f"file={modloop},format=raw,if=virtio,readonly=on",
        "-virtfs", f"local,path={repo_root},mount_tag=hostrepo,security_model=none,id=hostrepo",
        "-serial", f"unix:{serial_sock},server=on,wait=off",
        "-monitor", f"unix:{mon_sock},server=on,wait=off",
    ]
    if with_audio:
        cmd += ["-audiodev", "none,id=snd0", "-device", "virtio-sound-pci,audiodev=snd0"]
    if load_snap:
        cmd += ["-loadvm", SNAP_NAME]
    return cmd


def wait_connect(sock_path: Path, proc: subprocess.Popen, timeout: float = 15.0) -> socket.socket:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            err = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
            raise RuntimeError(f"qemu exited early (rc={proc.returncode}):\n{err}")
        if sock_path.exists():
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(str(sock_path))
                return s
            except OSError:
                s.close()
        time.sleep(0.05)
    raise TimeoutError(f"timed out connecting to {sock_path}")


def clone_snap(src: Path, dst: Path) -> None:
    if sys.platform == "darwin":
        r = subprocess.run(["cp", "-c", str(src), str(dst)], stderr=subprocess.DEVNULL)
        if r.returncode == 0:
            return
    shutil.copyfile(src, dst)


def monitor_cmd(mon: socket.socket, cmd: str, wait_sec: float = 0.2) -> str:
    mon.sendall((cmd + "\n").encode("utf-8"))
    mon.settimeout(wait_sec)
    out = b""
    deadline = time.monotonic() + max(wait_sec, 10.0) if cmd.startswith("savevm") else time.monotonic() + wait_sec
    while time.monotonic() < deadline:
        try:
            chunk = mon.recv(4096)
            if not chunk:
                break
            out += chunk
            if b"(qemu) " in out:
                break
        except socket.timeout:
            if not cmd.startswith("savevm"):
                break
    return out.decode("utf-8", errors="replace")


def read_until(sock: socket.socket, marker: str, timeout: float, stream_to=None) -> str:
    sock.settimeout(0.2)
    buf = ""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            data = sock.recv(4096)
            if not data:
                break
            text = data.decode("utf-8", errors="replace").replace("\r", "")
            buf += text
            if stream_to is not None:
                stream_to.write(text)
                stream_to.flush()
            if marker in buf:
                return buf
        except socket.timeout:
            continue
    raise TimeoutError(f"timed out waiting for {marker!r}; last output:\n{buf[-1000:]}")


def prepare(arch: str, cache_dir: Path, repo_root: Path, force: bool) -> None:
    arch_dir = cache_dir / arch
    arch_dir.mkdir(parents=True, exist_ok=True)
    snap_img = arch_dir / "snap.qcow2"
    marker_file = arch_dir / ".ready"
    ready_tag = f"{arch}-v2\n"
    if not force and snap_img.exists() and marker_file.exists() and marker_file.read_text(encoding="utf-8") == ready_tag:
        return

    base_url = f"https://dl-cdn.alpinelinux.org/alpine/{ALPINE_VER}/releases/{arch}/netboot"
    download(f"{base_url}/vmlinuz-virt", arch_dir / "vmlinuz-virt")
    download(f"{base_url}/initramfs-virt", arch_dir / "initramfs-virt")
    download(f"{base_url}/modloop-virt", arch_dir / "modloop-virt")
    build_initrd(arch_dir / "initramfs-virt", arch_dir / "initrd-vmia.img")

    if snap_img.exists():
        snap_img.unlink()
    subprocess.run(["qemu-img", "create", "-f", "qcow2", str(snap_img), "64M"], check=True, stdout=subprocess.DEVNULL)

    with tempfile.TemporaryDirectory(prefix="vmia-qprep-") as td:
        serial_sock = Path(td) / "serial.sock"
        mon_sock = Path(td) / "mon.sock"
        cmd = qemu_base_cmd(arch, arch_dir, snap_img, repo_root, serial_sock, mon_sock, load_snap=False)
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            ser = wait_connect(serial_sock, proc, 15.0)
            mon = wait_connect(mon_sock, proc, 15.0)
            monitor_cmd(mon, "", wait_sec=0.1)
            monitor_cmd(mon, "device_add virtio-sound-pci,audiodev=snd0,id=vsnd", wait_sec=0.2)
            # Drain initial monitor banner
            monitor_cmd(mon, "", wait_sec=0.2)
            read_until(ser, READY_MARKER, timeout=60.0)
            print(f"[qemu] {arch} booted in {time.monotonic() - t0:.2f}s; saving snapshot '{SNAP_NAME}'...", file=sys.stderr, flush=True)
            res = monitor_cmd(mon, f"savevm {SNAP_NAME}", wait_sec=2.0)
            if "Error" in res or "disabled" in res.lower() or "failed" in res.lower():
                raise RuntimeError(f"savevm failed: {res}")
            monitor_cmd(mon, "quit", wait_sec=0.5)
            ser.close()
            mon.close()
            proc.wait(timeout=10)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        marker_file.write_text(ready_tag, encoding="utf-8")
        print(f"[qemu] {arch} snapshot ready ({snap_img.stat().st_size // 1024} KiB)", file=sys.stderr, flush=True)


def run_cmd(arch: str, cache_dir: Path, repo_root: Path, command: str, timeout: float, with_audio: bool = False) -> int:
    arch_dir = cache_dir / arch
    ready_tag = f"{arch}-v2\n"
    marker = arch_dir / ".ready"
    if not marker.exists() or marker.read_text(encoding="utf-8") != ready_tag:
        prepare(arch, cache_dir, repo_root, force=False)

    with tempfile.TemporaryDirectory(prefix="vmia-qrun-") as td:
        serial_sock = Path(td) / "serial.sock"
        mon_sock = Path(td) / "mon.sock"
        run_snap = Path(td) / "snap.qcow2"
        clone_snap(arch_dir / "snap.qcow2", run_snap)
        cmd = qemu_base_cmd(arch, arch_dir, run_snap, repo_root, serial_sock, mon_sock, load_snap=not with_audio, with_audio=with_audio)
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            ser = wait_connect(serial_sock, proc, 15.0)
            mon = wait_connect(mon_sock, proc, 15.0)
            if with_audio:
                read_until(ser, READY_MARKER, timeout=60.0)
            # Send command as a single base64-encoded line so newlines/quotes are preserved verbatim.
            b64 = base64.b64encode(command.encode("utf-8")).decode("ascii")
            wire = f"echo '{b64}' | base64 -d > /tmp/_vmia_cmd.sh && sh /tmp/_vmia_cmd.sh\n"
            ser.sendall(wire.encode("ascii"))
            ser.settimeout(0.2)
            buf = ""
            deadline = time.monotonic() + timeout
            rc = 125
            while time.monotonic() < deadline:
                try:
                    data = ser.recv(4096)
                    if not data:
                        break
                    text = data.decode("utf-8", errors="replace").replace("\r", "")
                    buf += text
                    idx = buf.find(DONE_PREFIX)
                    if idx != -1:
                        nl = buf.find("\n", idx)
                        if nl != -1:
                            body = buf[:idx]
                            if body:
                                sys.stdout.write(body)
                                sys.stdout.flush()
                            rc_str = buf[idx + len(DONE_PREFIX):nl].strip()
                            rc = int(rc_str)
                            break
                    elif len(buf) > 256:
                        # Stream everything except tail that might contain partial marker
                        emit = buf[:-64]
                        buf = buf[-64:]
                        sys.stdout.write(emit)
                        sys.stdout.flush()
                except socket.timeout:
                    if proc.poll() is not None:
                        break
                    continue
            else:
                if buf:
                    sys.stdout.write(buf)
                    sys.stdout.flush()
                print(f"\n[qemu] command timed out after {timeout}s", file=sys.stderr)
                rc = 124

            try:
                monitor_cmd(mon, "quit", wait_sec=0.3)
            except OSError:
                pass
            ser.close()
            mon.close()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            return rc
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def main() -> int:
    parser = argparse.ArgumentParser(description="QEMU Alpine snapshot runner")
    sub = parser.add_subparsers(dest="action", required=True)

    p_prep = sub.add_parser("prepare")
    p_prep.add_argument("arch", choices=["x86_64", "aarch64"])
    p_prep.add_argument("--cache-dir", default=".moon/cache/qemu")
    p_prep.add_argument("--force", action="store_true")

    p_run = sub.add_parser("run")
    p_run.add_argument("arch", choices=["x86_64", "aarch64"])
    p_run.add_argument("--cache-dir", default=".moon/cache/qemu")
    p_run.add_argument("--timeout", type=float, default=120.0)
    p_run.add_argument("--audio", action="store_true")
    p_run.add_argument("cmd", nargs=argparse.REMAINDER)

    args = parser.parse_args()
    repo_root = Path.cwd().resolve()
    cache_dir = Path(args.cache_dir).resolve()

    if args.action == "prepare":
        prepare(args.arch, cache_dir, repo_root, args.force)
        return 0

    cmd_parts = args.cmd
    if cmd_parts and cmd_parts[0] == "--":
        cmd_parts = cmd_parts[1:]
    if not cmd_parts:
        print("missing command after --", file=sys.stderr)
        return 2
    command = " ".join(cmd_parts)
    return run_cmd(args.arch, cache_dir, repo_root, command, args.timeout, with_audio=args.audio)


if __name__ == "__main__":
    sys.exit(main())
