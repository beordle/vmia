#!/usr/bin/env python3
"""Check release contents and run the checkpoint acceptance test on supported hosts."""

import argparse
import importlib.util
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from urllib.parse import unquote, urlsplit

from check_distribution import check_notices

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/tools"))
from macho_fat import slices  # noqa: E402
NATIVE = {
    "linux-x86_64": ("vmia",),
    "linux-aarch64": ("vmia",),
    "macos-arm64": ("vmia", "ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker"),
    "macos-rosetta-x86_64": ("vmia",),
    "windows-x86_64": ("vmia.exe",),
    "windows-aarch64": ("vmia-arm64.exe",),
}
GUEST = {"linux-x86_64": ("x86_64-linux-musl", "4096"), "macos-arm64": ("aarch64-linux-musl", "16384")}
# The Mach-O executables of the macOS archive (refactor/51-release.md, refactor/06-hosts.md section
# 6.4.7) and their slices, in the order of the file: each one's CPU, its page zero, and the ad hoc
# signature build_macos_cross.sh gives it, as rcodesign prints it: the code signature flags and the
# one entitlement it must have (None: none). vmia is universal; its worker is the arm64 slice alone.
CPU_ARM64, CPU_X86_64 = 0x0100000C, 0x01000007
MACHO = {
    "macos-arm64": {
        "vmia": (
            # An x86-64 guest's low addresses need a page zero of one page and the rest of
            # runtime/tools/macho_low.py's layout (checked below).
            (CPU_X86_64, 0x1000, "ADHOC", None),
            (CPU_ARM64, None, "ADHOC", "com.apple.security.hypervisor"),
        ),
        "ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker": (
            (CPU_ARM64, None, "ADHOC | RUNTIME", "com.apple.security.app-sandbox"),
        ),
    },
}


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
    verify_macho(package, target)


def macho(name, data):
    """The CPU type, the page zero's size and whether it has a code signature, of a thin 64-bit Mach-O executable."""
    magic, cpu, _, filetype, commands = struct.unpack_from("<IiiII", data, 0)
    if magic != 0xFEEDFACF or filetype != 2:
        raise RuntimeError(f"{name}: not a 64-bit Mach-O executable")
    offset, pagezero, signed = 32, None, False
    for _ in range(commands):
        command, size = struct.unpack_from("<II", data, offset)
        if command == 0x19 and data[offset + 8:offset + 24].rstrip(b"\0") == b"__PAGEZERO":  # LC_SEGMENT_64
            pagezero = struct.unpack_from("<Q", data, offset + 32)[0]
        signed |= command == 0x1D  # LC_CODE_SIGNATURE
        offset += size
    return cpu & 0xFFFFFFFF, pagezero, signed


def low_layout(data):
    """None when an x86_64 slice has runtime/tools/macho_low.py's layout, else what it lacks."""
    spec = importlib.util.spec_from_file_location("macho_low", ROOT / "runtime/tools/macho_low.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    try:
        return module.check(data)
    except ValueError as error:
        return str(error)


def rcodesign():
    """rcodesign, the signer build_macos_cross.sh uses (runtime/tools/rcodesign.sh), or why there is none."""
    result = subprocess.run(["sh", ROOT / "runtime/tools/rcodesign.sh"], capture_output=True, text=True, timeout=300)
    if result.returncode:
        return None, result.stderr.strip() or "runtime/tools/rcodesign.sh failed"
    return result.stdout.strip(), None


def verify_macho(package, target):
    """The executables' headers, and on a host that is not a Mac their signatures as rcodesign reads them back."""
    signer = None
    for name, expected in MACHO.get(target, {}).items():
        try:
            found = slices((package / name).read_bytes())
        except ValueError as error:
            raise RuntimeError(f"{name}: {error}") from None
        if [cpu for cpu, _, _ in found] != [cpu for cpu, _, _, _ in expected]:
            raise RuntimeError(f"{name}: slices {[hex(cpu) for cpu, _, _ in found]}, expected "
                               f"{[hex(cpu) for cpu, _, _, _ in expected]}")
        for (cpu, _, data), (_, pagezero, flags, entitlement) in zip(found, expected):
            label = f"{name} ({cpu:#x})" if len(found) > 1 else name
            _, found_pagezero, signed = macho(label, data)
            if pagezero is not None and found_pagezero != pagezero:
                raise RuntimeError(f"{label}: page zero of {found_pagezero:#x} bytes, expected {pagezero:#x}")
            if cpu == CPU_X86_64:
                why = low_layout(data)
                if why:
                    raise RuntimeError(f"{label}: not laid out for a guest's low addresses: {why}")
            if not signed:
                raise RuntimeError(f"{label}: no code signature")
            if sys.platform == "darwin":
                continue  # Apple's codesign checks them in smoke()
            if signer is None:
                signer, why = rcodesign()
                if not signer:
                    print(f"{target}: signatures not read back: no rcodesign ({why})", flush=True)
                    signer = False
            if not signer:
                continue
            # rcodesign reads a thin file: each slice alone, as it was signed.
            with tempfile.NamedTemporaryFile(prefix="vmia-slice.") as thin:
                thin.write(data)
                thin.flush()
                info = subprocess.run([signer, "print-signature-info", thin.name], capture_output=True, text=True,
                                      timeout=60)
            if info.returncode or f"flags: CodeSignatureFlags({flags})" not in info.stdout:
                raise RuntimeError(f"{label}: not an ad hoc signature with the flags {flags}")
            keys = set(re.findall(r"<key>([^<]+)</key>", info.stdout))
            if (entitlement and entitlement not in keys) or (not entitlement and keys):
                raise RuntimeError(f"{label}: entitlements {sorted(keys)}, expected {entitlement or 'none'}")


def smoke(package, target, version_line, work):
    vmia = package / "vmia"
    # An Intel Mac runs the universal vmia's x86_64 slice alone: x86-64 guests only.
    intel_mac = target == "macos-arm64" and platform.machine() == "x86_64"
    if target == "macos-arm64":
        for path in (vmia, package / "ELFRuntimeWorker.app"):
            subprocess.run(["codesign", "--verify", "--strict", str(path)], check=True, timeout=30)
    version = subprocess.check_output([vmia, "--version"], text=True, timeout=15).strip()
    if version != version_line:
        raise RuntimeError(f"{vmia.name} reported the wrong version: {version}")
    guest_root = work / "root"
    fixture = guest_root / "usr/bin/counter"
    fixture.parent.mkdir(parents=True)
    triple, page = GUEST["linux-x86_64" if intel_mac else target]
    subprocess.run([os.environ.get("ZIG", "zig"), "cc", "-target", triple, "-O2", "-fPIE", "-static", "-pie",
                    f"-Wl,-z,max-page-size={page}", ROOT / "tests/matrix/counter.c", "-o", fixture],
                   check=True, timeout=90)
    subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local",
                    vmia, guest_root, "shadow", "shadow"], check=True, timeout=90)
    if target == "macos-arm64" and not intel_mac:
        # An x86-64 guest, which the arm64 slice hands to its x86_64 slice under Rosetta
        # (refactor/06-hosts.md 6.4.7).
        x86_root = work / "root-x86_64"
        (x86_root / "usr/bin").mkdir(parents=True)
        subprocess.run([os.environ.get("ZIG", "zig"), "cc", "-target", "x86_64-linux-musl", "-O2", "-fPIE", "-static",
                        "-pie", "-Wl,-z,max-page-size=4096", ROOT / "tests/matrix/counter.c",
                        "-o", x86_root / "usr/bin/counter"], check=True, timeout=90)
        subprocess.run([sys.executable, ROOT / "tests/matrix/counter_migrate.py", "local",
                        vmia, x86_root, "shadow", "shadow"], check=True, timeout=120)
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
