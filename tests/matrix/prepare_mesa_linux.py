#!/usr/bin/env python3
"""
Downloads and extracts Alpine 3.21 Mesa llvmpipe (libEGL, libGLESv2, swrast/llvmpipe DRI)
and the dynamic musl loader into an output directory, with zero root privileges and zero
host `apk` binary required. Used to live-test Linux `--gpu` (host/linux/gles_egl.c) inside
QEMU Alpine 3.21 for both x86_64 and aarch64.

Usage:
  python3 tests/matrix/prepare_mesa_linux.py OUT_DIR <x86_64|aarch64>
"""

import io
import os
import sys
import tarfile
import urllib.request
from pathlib import Path

ALPINE_MIRROR = "https://dl-cdn.alpinelinux.org/alpine/v3.21/main"
ROOT_PKGS = ["musl", "mesa-egl", "mesa-gles", "mesa-dri-gallium"]


def fetch(url: str, dest: Path) -> None:
    if dest.exists() and dest.stat().st_size > 0:
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".part")
    urllib.request.urlretrieve(url, tmp)
    tmp.replace(dest)


def parse_apkindex(index_tar: Path):
    pkgs = {}
    provides = {}
    with tarfile.open(index_tar, "r:gz") as tf:
        data = tf.extractfile("APKINDEX").read().decode("utf-8", errors="replace")
    cur = {}
    for line in data.splitlines():
        if not line:
            if "P" in cur and "V" in cur:
                name = cur["P"]
                pkgs[name] = cur
                provides.setdefault(name, name)
                for p in cur.get("p", "").split():
                    tok = p.split("=")[0].split("<")[0].split(">")[0]
                    provides.setdefault(tok, name)
            cur = {}
            continue
        if ":" in line:
            k, v = line.split(":", 1)
            cur[k] = v
    return pkgs, provides


def resolve_closure(roots, pkgs, provides):
    resolved = []
    seen = set()
    stack = list(roots)
    while stack:
        req = stack.pop()
        if not req or req.startswith("!"):
            continue
        tok = req.split("=")[0].split("<")[0].split(">")[0].split("~")[0]
        name = tok if tok in pkgs else provides.get(tok)
        if not name or name in seen or name not in pkgs:
            continue
        seen.add(name)
        resolved.append(name)
        for dep in pkgs[name].get("D", "").split():
            stack.append(dep)
    return resolved


def extract_apk(apk_path: Path, out_dir: Path) -> None:
    # Alpine .apk files are concatenated gzip streams (signature + control + data).
    # Python's tarfile with "r:gz" reads only the first gzip member when streams are concatenated;
    # split gzip members cleanly by scanning for raw gzip header boundaries or using zlib.
    import zlib

    raw = apk_path.read_bytes()
    offset = 0
    while offset < len(raw):
        decomp = zlib.decompressobj(16 + zlib.MAX_WBITS)
        try:
            chunk = decomp.decompress(raw[offset:])
            chunk += decomp.flush()
        except zlib.error:
            break
        consumed = len(raw) - offset - len(decomp.unused_data)
        if consumed <= 0:
            break
        offset += consumed
        if not chunk:
            continue
        try:
            with tarfile.open(fileobj=io.BytesIO(chunk), mode="r:") as tf:
                for m in tf.getmembers():
                    if m.name.startswith("."):
                        continue
                    target = out_dir / m.name
                    if m.isdir():
                        target.mkdir(parents=True, exist_ok=True)
                    elif m.issym():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        if target.is_symlink() or target.exists():
                            target.unlink()
                        os.symlink(m.linkname, target)
                    elif m.islnk():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        link_target = out_dir / m.linkname
                        if target.is_symlink() or target.exists():
                            target.unlink()
                        if link_target.exists():
                            os.link(link_target, target)
                    elif m.isfile():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        if target.is_symlink() or target.exists():
                            target.unlink()
                        f = tf.extractfile(m)
                        if f is not None:
                            target.write_bytes(f.read())
                            target.chmod(m.mode & 0o777)
        except tarfile.TarError:
            continue


def main() -> int:
    if len(sys.argv) != 3 or sys.argv[2] not in ("x86_64", "aarch64"):
        sys.stderr.write("usage: prepare_mesa_linux.py OUT_DIR <x86_64|aarch64>\n")
        return 2
    out_dir = Path(sys.argv[1]).resolve()
    arch = sys.argv[2]
    marker = out_dir / ".mesa_ready"
    if marker.exists():
        print(f"prepared {out_dir} ({arch}, cached)")
        return 0

    cache_root = Path(os.environ.get("VMIA_CACHE_DIR", str(Path.home() / ".cache" / "vmia-matrix")))
    apk_cache = cache_root / "downloads" / f"alpine-apk-v3.21-{arch}"
    index_path = apk_cache / "APKINDEX.tar.gz"
    fetch(f"{ALPINE_MIRROR}/{arch}/APKINDEX.tar.gz", index_path)
    pkgs, provides = parse_apkindex(index_path)
    closure = resolve_closure(ROOT_PKGS, pkgs, provides)

    out_dir.mkdir(parents=True, exist_ok=True)
    for name in sorted(closure):
        ver = pkgs[name]["V"]
        fname = f"{name}-{ver}.apk"
        apk_path = apk_cache / fname
        fetch(f"{ALPINE_MIRROR}/{arch}/{fname}", apk_path)
        extract_apk(apk_path, out_dir)

    marker.write_text("\n".join(sorted(closure)) + "\n", encoding="utf-8")
    print(f"prepared {out_dir} ({arch}, {len(closure)} packages)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
