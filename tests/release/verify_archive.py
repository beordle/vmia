#!/usr/bin/env python3
"""Check release contents and run the checkpoint acceptance test on supported hosts."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from urllib.parse import unquote, urlsplit

from check_distribution import check_notices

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


def verify_docs(package, target, version, commit):
    tag = subprocess.run(["git", "rev-parse", "--quiet", "--verify", f"refs/tags/{version}^{{commit}}"],
                         cwd=ROOT, capture_output=True, text=True)
    ref = version if tag.stdout.strip() == commit else commit
    repo = "https://github.com/beordle/vmia/blob/"
    source_docs = f"{repo}{ref}/"
    source_files = set(subprocess.check_output(["git", "ls-tree", "-r", "--name-only", commit],
                                               cwd=ROOT, text=True).splitlines())
    package = package.resolve()
    quick_start = (package / "README.md").read_text()
    if not quick_start.startswith(f"# VMIA Quick Start\n\nVMIA Alpha `{version}` for `{target}`.\n"):
        raise RuntimeError("README.md is missing the release Quick Start")
    if f"]({source_docs}README.md)" not in quick_start:
        raise RuntimeError("Quick Start must link to the source README at the release ref")

    for name in ("THIRD_PARTY_NOTICES.md", "RELEASE_SUPPORT.md"):
        packaged = (package / name).read_text().replace(f"]({source_docs}", "](")
        if packaged != (ROOT / name).read_text():
            raise RuntimeError(f"unexpected changes to release document: {name}")

    for md in sorted(package.glob("*.md")):
        for link in re.findall(r"\]\(([^)\s]+)", md.read_text()):
            if link.startswith(repo):
                path = unquote(urlsplit(link).path)
                if not link.startswith(source_docs) or path.removeprefix(urlsplit(source_docs).path) not in source_files:
                    raise RuntimeError(f"{md.name}: invalid versioned source link: {link}")
                continue
            url = urlsplit(link)
            if url.scheme or url.netloc or not url.path:
                continue
            local = (md.parent / unquote(url.path)).resolve()
            if not local.is_relative_to(package) or not local.exists():
                raise RuntimeError(f"{md.name}: broken package link: {link}")


def verify_contents(package, target, version, commit, version_line):
    check_notices(package)
    verify_docs(package, target, version, commit)
    if (package / "BUILD-INFO").read_text() != version_line + "\n":
        raise RuntimeError("BUILD-INFO does not match the requested version and commit")
    if target == "wasm":
        for name in ("vmia.wasm", "vmia-mt.wasm"):
            with (package / name).open("rb") as module:
                data = module.read()
                if b".debug_info" in data or bytes(ROOT) + b"/" in data:
                    raise RuntimeError(f"build path or debug information in {name}")
                if data[:8] != b"\0asm\x01\0\0\0":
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
    if target == "linux-x86_64":
        subprocess.run([sys.executable, ROOT / "examples/coding-agent/run.py", "all", "--vmia", vmia],
                       check=True, timeout=300)
    pack = work / "counter.pack"
    subprocess.run([sys.executable, ROOT / "runtime/tools/pack_rootfs.py", guest_root, pack], check=True, timeout=30)
    for extra in ([], ["--fork"]):
        subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local", "--handoff",
                        *extra, vmia, pack, "shadow", "shadow"], check=True, timeout=90)
    subprocess.run([sys.executable, ROOT / "tests/matrix/managed_handoff.py", vmia, pack],
                   check=True, timeout=120)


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
            verify_contents(package, args.target, args.version, args.commit, version_line)
            if args.target in GUEST and not args.inspect_only:
                smoke(package, args.target, version_line, work)
                print(f"{args.target}: archive, documentation links, version and ELF checkpoint acceptance passed", flush=True)
            else:
                print(f"{args.target}: archive contents and documentation links verified (execution unchecked)", flush=True)
    except (OSError, RuntimeError, ValueError, shutil.ReadError, subprocess.SubprocessError) as error:
        print(f"{args.target}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
