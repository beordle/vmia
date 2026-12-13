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

    if f"]({source_docs}docs/install.md)" not in quick_start:
        raise RuntimeError("Quick Start must link to installation and offline setup")
    if target in GUEST and "./vmia shell -- cat /etc/alpine-release" not in quick_start:
        raise RuntimeError("Native Quick Start needs a non-interactive first-run check")
    if target.startswith("windows-"):
        exe, = NATIVE[target]
        if f"double-click `{exe}`" not in quick_start or f".\\{exe} shell\n" not in quick_start or "pack_rootfs.py" in quick_start:
            raise RuntimeError("Windows Quick Start must start the bundled CLI without a source checkout")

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
    notices = (ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
    for name in ["LICENSE", "SECURITY.md", *notices]:
        if (package / name).read_bytes() != (ROOT / name).read_bytes():
            raise RuntimeError(f"missing or incorrect release document: {name}")
    verify_docs(package, target, version, commit)
    if (package / "BUILD-INFO").read_text() != version_line + "\n":
        raise RuntimeError("BUILD-INFO does not match the requested version and commit")
    if target == "wasm":
        for name in ("vmia.wasm", "vmia-mt.wasm"):
            with (package / name).open("rb") as module:
                if module.read(8) != b"\0asm\x01\0\0\0":
                    raise RuntimeError(f"invalid WebAssembly module: {name}")
        return
    if (package / "handoff.py").read_bytes() != (ROOT / "runtime/tools/handoff.py").read_bytes():
        raise RuntimeError("unexpected handoff controller")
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
    # The built-in empty root must reach argument validation without an image lookup.
    empty = subprocess.run([vmia, "run", "scratch"], text=True, capture_output=True, timeout=15,
                           env={**os.environ, "VMIA_HOME": str(work / "fresh-state")})
    if empty.returncode != 125 or "name the program" not in empty.stderr:
        raise RuntimeError(f"scratch did not select the empty root: {empty.stderr}")
    guest_root = work / "root"
    fixture = guest_root / "usr/bin/counter"
    fixture.parent.mkdir(parents=True)
    triple, page = GUEST[target]
    subprocess.run([os.environ.get("ZIG", "zig"), "cc", "-target", triple, "-O2", "-fPIE", "-static", "-pie",
                    f"-Wl,-z,max-page-size={page}", ROOT / "tests/matrix/counter.c", "-o", fixture],
                   check=True, timeout=90)
    if target == "linux-x86_64":
        # Copying /usr/bin into a fresh upper restores directory modes under the worker filter.
        links = fixture.with_name("guest-links")
        subprocess.run([os.environ.get("ZIG", "zig"), "cc", "-target", triple, "-O2", "-fPIE", "-static", "-pie",
                        ROOT / "tests/release/guest_links.c", "-o", links], check=True, timeout=90)
        upper = work / "upper"
        upper.mkdir()
        subprocess.run([vmia, "run", "--root", guest_root, "--upper", upper, "-w", "/usr/bin", "/usr/bin/guest-links"],
                       check=True, timeout=30, env={**os.environ, "VMIA_HOME": str(work / "links-state")})
        if not (upper / "usr/bin").is_dir():
            raise RuntimeError("guest did not copy /usr/bin into the writable layer")
        links.unlink()
    subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local",
                    vmia, guest_root, "shadow", "shadow"], check=True, timeout=90)
    pack = work / "counter.pack"
    subprocess.run([sys.executable, ROOT / "runtime/tools/pack_rootfs.py", guest_root, pack], check=True, timeout=30)
    for extra in ([], ["--fork"]):
        subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local", "--handoff",
                        *extra, vmia, pack, "shadow", "shadow"], check=True, timeout=90)
    subprocess.run([sys.executable, ROOT / "tests/matrix/managed_handoff.py", vmia, pack],
                   check=True, timeout=120)
    subprocess.run([sys.executable, ROOT / "tests/matrix/handoff_soak.py", vmia, pack, "--rounds", "2"],
                   check=True, timeout=180)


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
