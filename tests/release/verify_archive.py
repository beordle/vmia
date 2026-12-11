#!/usr/bin/env python3
"""Check release contents and run the checkpoint acceptance test on supported hosts."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
NATIVE = {
    "linux-x86_64": ("vmia",),
    "linux-aarch64": ("vmia",),
    "macos-arm64": ("vmia", "ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"),
    "macos-rosetta-x86_64": ("vmia",),
    "windows-x86_64": ("vmia.exe",),
    "windows-aarch64": ("vmia-arm64.exe",),
}
GUEST = {"linux-x86_64": ("x86_64-linux-musl", "4096"), "macos-arm64": ("aarch64-linux-musl", "16384")}


def verify_contents(package, target, version_line):
    notices = (ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
    for name in ["LICENSE", "README.md", "SECURITY.md", "THIRD_PARTY_NOTICES.md", "RELEASE_SUPPORT.md", *notices]:
        if (package / name).read_bytes() != (ROOT / name).read_bytes():
            raise RuntimeError(f"missing or incorrect release document: {name}")
    if (package / "BUILD-INFO").read_text() != version_line + "\n":
        raise RuntimeError("BUILD-INFO does not match the requested version and commit")
    if target == "wasm":
        for name in ("vmia.wasm", "vmia-mt.wasm"):
            with (package / name).open("rb") as module:
                if module.read(8) != b"\0asm\x01\0\0\0":
                    raise RuntimeError(f"invalid WebAssembly module: {name}")
        return
    for name in NATIVE[target]:
        if (version_line + "\0").encode() not in (package / name).read_bytes():
            raise RuntimeError(f"missing embedded build metadata: {name}")


def smoke(package, target, version_line, work):
    vmia = package / "vmia"
    if target == "macos-arm64":
        for path in (vmia, package / "ELFRuntimeWorker.app"):
            subprocess.run(["codesign", "--verify", "--strict", str(path)], check=True, timeout=30)
    version = subprocess.check_output([vmia, "--version"], text=True, timeout=15).strip()
    if version != version_line:
        raise RuntimeError(f"{vmia.name} reported the wrong version: {version}")
    guest_root = work / "root"
    fixture = guest_root / "usr/bin/counter"
    fixture.parent.mkdir(parents=True)
    triple, page = GUEST[target]
    subprocess.run([os.environ.get("ZIG", "zig"), "cc", "-target", triple, "-O2", "-fPIE", "-static", "-pie",
                    f"-Wl,-z,max-page-size={page}", ROOT / "tests/matrix/counter.c", "-o", fixture],
                   check=True, timeout=90)
    subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local",
                    vmia, guest_root, "shadow", "shadow"], check=True, timeout=90)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", choices=(*NATIVE, "wasm"))
    parser.add_argument("archive", type=Path)
    parser.add_argument("version")
    parser.add_argument("commit")
    parser.add_argument("--inspect-only", action="store_true", help="verify contents without executing the artifact")
    args = parser.parse_args()
    version_line = f"vmia {args.version} ({args.commit})"
    try:
        with tempfile.TemporaryDirectory(prefix="vmia-release.", dir="/tmp") as tmp:
            work = Path(tmp)
            if args.target.startswith("windows-"):
                shutil.unpack_archive(args.archive, work, "zip")
            else:
                shutil.unpack_archive(args.archive, work, "gztar", filter="data")
            package = work / f"vmia-{args.target}"
            verify_contents(package, args.target, version_line)
            if args.target in GUEST and not args.inspect_only:
                smoke(package, args.target, version_line, work)
                print(f"{args.target}: archive, version and ELF checkpoint acceptance passed", flush=True)
            else:
                print(f"{args.target}: archive contents verified (execution unchecked)", flush=True)
    except (OSError, RuntimeError, ValueError, shutil.ReadError, subprocess.SubprocessError) as error:
        print(f"{args.target}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
