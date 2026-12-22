#!/usr/bin/env python3
"""vmia-mkapk: Alpine v2 .apk & APKINDEX.tar.gz builder for native wasm32-vmia-musl packages.

Features:
  - Scans every \\0asm binary / shared library in the staging root, parsing Wasm `dylink.0`
    WASM_DYLINK_NEEDED entries to auto-generate `wasm32-so:<name>` dependencies and provides.
  - Builds real Alpine v2 .apk archives (optional RSA signature stream + control tar.gz +
    data tar.gz with SHA-256 `datahash` and `C:Q1...` SHA-1 control digest).
  - Builds signed dual-arch (x86_64 + aarch64) Alpine Overlay repositories (`APKINDEX.tar.gz`)
    so unmodified Alpine `apk add` installs native wasm32 packages with full RSA verification
    (no `--allow-untrusted` needed) and seamlessly falls back to official ELF packages.

Subcommands:
  keygen --out-dir DIR [--name vmia.rsa]
  pack   --root DIR --out FILE --name PKG --ver VER [--arch noarch|x86_64|aarch64]
         [--desc TEXT] [--url URL] [--license LIC] [--priority 100]
         [--depend DEP ...] [--provides PROV ...] [--replaces REP ...]
         [--key PRIV.PEM] [--key-name vmia.rsa.pub]
  index  --repo DIR [--arches x86_64,aarch64] [--desc TEXT]
         [--key PRIV.PEM] [--key-name vmia.rsa.pub]
"""
import argparse
import base64
import gzip
import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
import time


WASM_MAGIC = b"\x00asm"


def _read_uleb(buf: bytes, pos: int):
    val = 0
    shift = 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7
    return val, pos


def parse_wasm_dylink_needed(path: str):
    """Return list of NEEDED sonames from a Wasm module's `dylink.0` custom section."""
    with open(path, "rb") as f:
        head = f.read(8)
        if len(head) < 8 or head[:4] != WASM_MAGIC:
            return None
        data = head + f.read()
    pos = 8
    needed = []
    while pos < len(data):
        sec_id = data[pos]
        pos += 1
        sec_len, pos = _read_uleb(data, pos)
        sec_end = pos + sec_len
        if sec_id == 0:
            nlen, p = _read_uleb(data, pos)
            name = data[p : p + nlen].decode("utf-8", errors="replace")
            p += nlen
            if name == "dylink.0":
                while p < sec_end:
                    sub_id = data[p]
                    p += 1
                    sub_len, p = _read_uleb(data, p)
                    sub_end = p + sub_len
                    if sub_id == 2:  # WASM_DYLINK_NEEDED
                        cnt, q = _read_uleb(data, p)
                        for _ in range(cnt):
                            slen, q = _read_uleb(data, q)
                            s = data[q : q + slen].decode("utf-8", errors="replace")
                            q += slen
                            if s:
                                needed.append(s)
                    p = sub_end
        pos = sec_end
    return needed


def scan_wasm_deps(root_dir: str):
    """Walk staging root_dir and auto-discover wasm32-so provides & depends."""
    provides = set()
    depends = set()
    installed_size = 0
    for dirpath, _dirnames, filenames in os.walk(root_dir):
        for fn in sorted(filenames):
            full = os.path.join(dirpath, fn)
            if os.path.islink(full):
                rel = os.path.relpath(full, root_dir).replace("\\", "/")
                if (rel.startswith("usr/lib/wasm32/") or rel.startswith("lib/wasm32/")) and ".so" in fn:
                    provides.add(f"wasm32-so:{fn}")
                continue
            st = os.lstat(full)
            installed_size += st.st_size
            needed = parse_wasm_dylink_needed(full)
            if needed is None:
                continue
            rel = os.path.relpath(full, root_dir).replace("\\", "/")
            if (rel.startswith("usr/lib/wasm32/") or rel.startswith("lib/wasm32/")) and ".so" in fn:
                provides.add(f"wasm32-so:{fn}")
            for dep in needed:
                depends.add(f"wasm32-so:{os.path.basename(dep)}")
    depends -= provides
    return sorted(provides), sorted(depends), installed_size


def _make_tar_gz(entries, strip_eof=False, mtime=0, pax=False):
    """Build a deterministic gzip-compressed tar stream.

    entries: list of (tarinfo, data_bytes_or_None)
    If strip_eof=True, trims trailing 1024-byte zero tar EOF blocks (Alpine apk v2 control stream).
    If pax=True, writes PAX format (used for data stream with APK-TOOLS.checksum.SHA1 headers).
    """
    tar_buf = io.BytesIO()
    fmt = tarfile.PAX_FORMAT if pax else tarfile.USTAR_FORMAT
    with tarfile.open(fileobj=tar_buf, mode="w", format=fmt) as tf:
        for ti, data in entries:
            ti.mtime = mtime
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "root"
            if data is not None:
                ti.size = len(data)
                tf.addfile(ti, io.BytesIO(data))
            else:
                tf.addfile(ti)
    raw_tar = tar_buf.getvalue()
    if strip_eof:
        while len(raw_tar) >= 512 and raw_tar[-512:] == b"\x00" * 512:
            raw_tar = raw_tar[:-512]
    gz_buf = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=gz_buf, compresslevel=9, mtime=0) as gz:
        gz.write(raw_tar)
    return gz_buf.getvalue()


def _sign_rsa_sha1(priv_key_path: str, data: bytes) -> bytes:
    proc = subprocess.run(
        ["openssl", "dgst", "-sha1", "-sign", priv_key_path],
        input=data,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    )
    return proc.stdout


def _make_sig_stream(priv_key_path: str, key_name: str, payload: bytes, mtime: int) -> bytes:
    sig = _sign_rsa_sha1(priv_key_path, payload)
    ti = tarfile.TarInfo(name=f".SIGN.RSA.{key_name}")
    ti.type = tarfile.REGTYPE
    ti.mode = 0o644
    return _make_tar_gz([(ti, sig)], strip_eof=True, mtime=mtime)


def _split_gzip_streams(data: bytes):
    """Split concatenated gzip streams (signature?, control, data) into raw byte slices."""
    import zlib

    streams = []
    pos = 0
    while pos < len(data):
        d = zlib.decompressobj(16 + zlib.MAX_WBITS)
        d.decompress(data[pos:])
        consumed = len(data) - pos - len(d.unused_data)
        if consumed <= 0:
            break
        streams.append(data[pos : pos + consumed])
        pos += consumed
    return streams


def cmd_keygen(args):
    os.makedirs(args.out_dir, exist_ok=True)
    priv = os.path.join(args.out_dir, args.name)
    pub = os.path.join(args.out_dir, f"{args.name}.pub")
    subprocess.run(["openssl", "genrsa", "-out", priv, "2048"], check=True, stderr=subprocess.DEVNULL)
    subprocess.run(["openssl", "rsa", "-in", priv, "-pubout", "-out", pub], check=True, stderr=subprocess.DEVNULL)
    print(f"generated {priv} and {pub}")


def cmd_pack(args):
    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        raise SystemExit(f"root dir not found: {root}")
    builddate = int(args.builddate or time.time())
    auto_prov, auto_dep, installed_size = scan_wasm_deps(root)

    # 1. Build data tar.gz
    data_entries = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        filenames.sort()
        rel_dir = os.path.relpath(dirpath, root).replace("\\", "/")
        if rel_dir != ".":
            ti = tarfile.TarInfo(name=rel_dir)
            ti.type = tarfile.DIRTYPE
            ti.mode = os.lstat(dirpath).st_mode & 0o7777
            data_entries.append((ti, None))
        for fn in filenames:
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, root).replace("\\", "/")
            st = os.lstat(full)
            ti = tarfile.TarInfo(name=rel)
            if os.path.islink(full):
                ti.type = tarfile.SYMTYPE
                ti.linkname = os.readlink(full)
                ti.mode = 0o777
                data_entries.append((ti, None))
            else:
                ti.type = tarfile.REGTYPE
                ti.mode = st.st_mode & 0o7777
                with open(full, "rb") as f:
                    blob = f.read()
                ti.pax_headers = {"APK-TOOLS.checksum.SHA1": hashlib.sha1(blob).hexdigest()}
                data_entries.append((ti, blob))

    data_stream = _make_tar_gz(data_entries, strip_eof=False, mtime=builddate, pax=True)
    datahash = hashlib.sha256(data_stream).hexdigest()

    # 2. Build .PKGINFO + control tar.gz
    depends = list(dict.fromkeys(auto_dep + (args.depend or [])))
    provides = list(dict.fromkeys(auto_prov + (args.provides or [])))
    replaces = list(dict.fromkeys(args.replaces or []))

    lines = [
        f"# Generated by vmia-mkapk",
        f"pkgname = {args.name}",
        f"pkgver = {args.ver}",
        f"pkgdesc = {args.desc}",
        f"url = {args.url}",
        f"builddate = {builddate}",
        f"packager = vmia-mkapk",
        f"size = {installed_size}",
        f"arch = {args.arch}",
        f"origin = {args.origin or args.name}",
        f"license = {args.license}",
    ]
    if args.priority is not None:
        lines.append(f"provider_priority = {args.priority}")
    for r in replaces:
        lines.append(f"replaces = {r}")
    for d in depends:
        lines.append(f"depend = {d}")
    for p in provides:
        lines.append(f"provides = {p}")
    lines.append(f"datahash = {datahash}")
    pkginfo_bytes = ("\n".join(lines) + "\n").encode("utf-8")

    ti_info = tarfile.TarInfo(name=".PKGINFO")
    ti_info.type = tarfile.REGTYPE
    ti_info.mode = 0o644
    ctrl_stream = _make_tar_gz([(ti_info, pkginfo_bytes)], strip_eof=True, mtime=builddate)

    # 3. Optional RSA signature stream
    sig_stream = b""
    if args.key:
        key_name = args.key_name or (os.path.basename(args.key) + ".pub")
        sig_stream = _make_sig_stream(args.key, key_name, ctrl_stream, builddate)

    out_path = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(sig_stream)
        f.write(ctrl_stream)
        f.write(data_stream)
    print(f"packed {out_path} (size={installed_size}, provides={provides}, depends={depends})")


def _parse_apk_record(apk_path: str):
    raw = open(apk_path, "rb").read()
    streams = _split_gzip_streams(raw)
    if len(streams) < 2:
        raise RuntimeError(f"invalid apk (expected >= 2 gzip streams): {apk_path}")
    # Control stream is the one containing .PKGINFO (index 0 if unsigned, index 1 if signed)
    ctrl_stream = None
    pkginfo_text = None
    for s in streams[:-1]:
        try:
            with tarfile.open(fileobj=io.BytesIO(gzip.decompress(s)), mode="r:") as tf:
                names = tf.getnames()
                if ".PKGINFO" in names:
                    ctrl_stream = s
                    pkginfo_text = tf.extractfile(".PKGINFO").read().decode("utf-8")
                    break
        except Exception:
            continue
    if ctrl_stream is None or pkginfo_text is None:
        raise RuntimeError(f"no .PKGINFO found in {apk_path}")

    fields = {}
    multi = {"depend": [], "provides": [], "replaces": []}
    for line in pkginfo_text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = [x.strip() for x in line.split("=", 1)]
        if k in multi:
            multi[k].append(v)
        else:
            fields[k] = v

    c_hash = "Q1" + base64.b64encode(hashlib.sha1(ctrl_stream).digest()).decode("ascii")
    rec = [
        f"C:{c_hash}",
        f"P:{fields['pkgname']}",
        f"V:{fields['pkgver']}",
        f"A:{fields.get('arch', 'noarch')}",
        f"S:{len(raw)}",
        f"I:{fields.get('size', '0')}",
        f"T:{fields.get('pkgdesc', '')}",
        f"U:{fields.get('url', '')}",
        f"L:{fields.get('license', 'MIT')}",
        f"o:{fields.get('origin', fields['pkgname'])}",
        f"t:{fields.get('builddate', '0')}",
    ]
    if "provider_priority" in fields:
        rec.append(f"k:{fields['provider_priority']}")
    if multi["depend"]:
        rec.append("D:" + " ".join(multi["depend"]))
    if multi["provides"]:
        rec.append("p:" + " ".join(multi["provides"]))
    if multi["replaces"]:
        rec.append("r:" + " ".join(multi["replaces"]))
    return "\n".join(rec) + "\n\n"


def cmd_index(args):
    repo_dir = os.path.abspath(args.repo)
    arches = [a.strip() for a in args.arches.split(",") if a.strip()]
    builddate = int(time.time())

    # Collect top-level .apk files (for A:noarch packages, Alpine apk fetches from <repo>/noarch/!)
    top_apks = [
        os.path.join(repo_dir, fn)
        for fn in sorted(os.listdir(repo_dir))
        if fn.endswith(".apk") and os.path.isfile(os.path.join(repo_dir, fn))
    ]
    if top_apks:
        noarch_dir = os.path.join(repo_dir, "noarch")
        os.makedirs(noarch_dir, exist_ok=True)
        for src_apk in top_apks:
            dst_apk = os.path.join(noarch_dir, os.path.basename(src_apk))
            if not os.path.exists(dst_apk) or os.path.getmtime(src_apk) > os.path.getmtime(dst_apk):
                shutil.copy2(src_apk, dst_apk)

    for arch in arches:
        arch_dir = os.path.join(repo_dir, arch)
        os.makedirs(arch_dir, exist_ok=True)
        for src_apk in top_apks:
            dst_apk = os.path.join(arch_dir, os.path.basename(src_apk))
            if not os.path.exists(dst_apk) or os.path.getmtime(src_apk) > os.path.getmtime(dst_apk):
                shutil.copy2(src_apk, dst_apk)

        apk_files = [
            os.path.join(arch_dir, fn)
            for fn in sorted(os.listdir(arch_dir))
            if fn.endswith(".apk")
        ]
        index_text = "".join(_parse_apk_record(p) for p in apk_files).encode("utf-8")
        desc_bytes = (args.desc + "\n").encode("utf-8")

        ti_desc = tarfile.TarInfo(name="DESCRIPTION")
        ti_desc.type = tarfile.REGTYPE
        ti_desc.mode = 0o644
        ti_idx = tarfile.TarInfo(name="APKINDEX")
        ti_idx.type = tarfile.REGTYPE
        ti_idx.mode = 0o644
        idx_stream = _make_tar_gz([(ti_desc, desc_bytes), (ti_idx, index_text)], strip_eof=False, mtime=builddate)

        sig_stream = b""
        if args.key:
            key_name = args.key_name or (os.path.basename(args.key) + ".pub")
            sig_stream = _make_sig_stream(args.key, key_name, idx_stream, builddate)

        out_idx = os.path.join(arch_dir, "APKINDEX.tar.gz")
        with open(out_idx, "wb") as f:
            f.write(sig_stream)
            f.write(idx_stream)
        print(f"indexed {out_idx} ({len(apk_files)} packages)")


def main():
    ap = argparse.ArgumentParser(prog="vmia-mkapk")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_kg = sub.add_parser("keygen", help="Generate RSA-2048 signing keypair")
    p_kg.add_argument("--out-dir", required=True)
    p_kg.add_argument("--name", default="vmia.rsa")
    p_kg.set_defaults(func=cmd_keygen)

    p_pk = sub.add_parser("pack", help="Pack a staging root into an Alpine v2 .apk")
    p_pk.add_argument("--root", required=True)
    p_pk.add_argument("--out", required=True)
    p_pk.add_argument("--name", required=True)
    p_pk.add_argument("--ver", required=True)
    p_pk.add_argument("--arch", default="noarch")
    p_pk.add_argument("--desc", default="VMIA native wasm32 package")
    p_pk.add_argument("--url", default="https://vmia.dev")
    p_pk.add_argument("--origin", default=None)
    p_pk.add_argument("--license", default="MIT")
    p_pk.add_argument("--priority", type=int, default=100)
    p_pk.add_argument("--depend", action="append")
    p_pk.add_argument("--provides", action="append")
    p_pk.add_argument("--replaces", action="append")
    p_pk.add_argument("--builddate", type=int, default=0)
    p_pk.add_argument("--key", default=None)
    p_pk.add_argument("--key-name", default=None)
    p_pk.set_defaults(func=cmd_pack)

    p_ix = sub.add_parser("index", help="Build dual-arch signed APKINDEX.tar.gz")
    p_ix.add_argument("--repo", required=True)
    p_ix.add_argument("--arches", default="x86_64,aarch64")
    p_ix.add_argument("--desc", default="VMIA native wasm32 Alpine Overlay")
    p_ix.add_argument("--key", default=None)
    p_ix.add_argument("--key-name", default=None)
    p_ix.set_defaults(func=cmd_index)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
