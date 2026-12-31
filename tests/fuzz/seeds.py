#!/usr/bin/env python3
"""Makes the seed corpus of each harness of tests/fuzz with the project's own tools.

    python3 tests/fuzz/seeds.py OUT_DIR --snapshots MAKE_SNAPSHOTS [--cc CC]

Writes OUT_DIR/HARNESS/NAME for each harness (tests/fuzz/run.sh builds MAKE_SNAPSHOTS):

  fuzz_archive             the compressed vectors of tests/core/archive_vectors.h (gzip: stored,
                           fixed and dynamic blocks, two members; zstd: one and two frames), the
                           tar archive of tests/core/archive_vectors.py's small_tar() as it is, and
                           a tree of this script's in each of tar's formats (ustar, GNU, pax, V7),
                           plain and gzip'ed
  fuzz_imagefs             that tree packed by runtime/tools/pack_rootfs.py (ELFROOT3), and the same
                           records written as ELFROOT1 and ELFROOT2
  fuzz_elf                 programs of the host's C compiler (CC): static PIE without libc, a PIE
                           against libc with PT_INTERP and DT_NEEDED, and "#!" scripts
  fuzz_http                responses as servers send them: Content-Length, chunked with a trailer,
                           100 Continue first, a 206 with its Content-Range, a redirection, a CONNECT
  fuzz_snapshot_restore,   the snapshots core's writer takes of the restore harness's world
  fuzz_snapshot_inventory  (tests/fuzz/make_snapshots.c): as it is, with nothing packed, a session of two
  fuzz_lz4                 blocks of snapshot_lz4_compress's format, written by this script
  fuzz_ir_share            files of the IR JIT's kept translations (arch/ir/ir_jit_share_file.h),
                           written by this script: three blobs with their table, index and tail,
                           and one whose index has two keys in one slot's run

Nothing here is committed: every run makes them again.
"""

import argparse
import gzip
import importlib.util
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent


def write(out, harness, name, data):
    directory = out / harness
    directory.mkdir(parents=True, exist_ok=True)
    (directory / name).write_bytes(data)


def archive_vectors():
    """The byte arrays of tests/core/archive_vectors.h, by name."""
    text = (ROOT / "tests/core/archive_vectors.h").read_text()
    vectors = {}
    for match in re.finditer(r"static const unsigned char (\w+)\[\d+\] = \{(.*?)\};", text, re.S):
        vectors[match.group(1)] = bytes(int(b, 16) for b in re.findall(r"0x([0-9a-f]{2})", match.group(2)))
    return vectors


def load_module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def make_tree(root):
    """A small root file system: directories, files, links absolute and relative, a long name."""
    (root / "bin").mkdir()
    (root / "bin/busybox").write_bytes(b"\x7fELF" + bytes(60))
    os.symlink("/bin/busybox", root / "bin/sh")
    os.symlink("busybox", root / "bin/ls")
    (root / "etc").mkdir()
    (root / "etc/passwd").write_text("root:x:0:0:root:/root:/bin/sh\n")
    os.symlink("../bin", root / "etc/up")
    (root / "usr/lib").mkdir(parents=True)
    (root / "usr/lib/libz.so.1").write_bytes(bytes(range(256)) * 3)
    (root / "usr/share/doc").mkdir(parents=True)
    (root / ("usr/share/doc/" + "n" * 120)).write_text("a long name\n")
    (root / "empty").mkdir()
    (root / "tmp").mkdir()
    os.chmod(root / "tmp", 0o1777)


def tar_of(root, format):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=format) as tar:
        for path in sorted(root.rglob("*")):
            info = tar.gettarinfo(str(path), arcname=str(path.relative_to(root)))
            info.uid = info.gid = 0
            info.uname = info.gname = "root"
            info.mtime = 1700000000
            if format == tarfile.USTAR_FORMAT and len(info.name) > 99 and "/" not in info.name[-100:]:
                continue
            if info.isfile():
                with open(path, "rb") as handle:
                    tar.addfile(info, handle)
            else:
                tar.addfile(info)
    return buffer.getvalue()


def v7_of(data):
    """A ustar archive made V7: no magic, no version, the checksum made again."""
    out = bytearray(data)
    for at in range(0, len(out) - 512, 512):
        block = out[at:at + 512]
        if block[257:262] != b"ustar":
            continue
        block[257:265] = bytes(8)
        block[148:156] = b" " * 8
        block[148:156] = b"%06o\0 " % sum(block)
        out[at:at + 512] = block
    return bytes(out)


def seeds_archive(out, tree):
    vectors = archive_vectors()
    for name, data in vectors.items():
        write(out, "fuzz_archive", name, data)
    small = load_module(ROOT / "tests/core/archive_vectors.py", "archive_vectors").small_tar()
    write(out, "fuzz_archive", "small_tar", small)
    for format, name in ((tarfile.USTAR_FORMAT, "ustar"), (tarfile.GNU_FORMAT, "gnu"), (tarfile.PAX_FORMAT, "pax")):
        data = tar_of(tree, format)
        write(out, "fuzz_archive", f"tree_{name}.tar", data)
        write(out, "fuzz_archive", f"tree_{name}.tar.gz", gzip.compress(data, mtime=0))
        if format == tarfile.USTAR_FORMAT:
            write(out, "fuzz_archive", "tree_v7.tar", v7_of(data))


def seeds_imagefs(out, tree):
    with tempfile.TemporaryDirectory() as scratch:
        pack = Path(scratch) / "tree.pack"
        subprocess.run([sys.executable, "-I", str(ROOT / "runtime/tools/pack_rootfs.py"), str(tree), str(pack)],
                       check=True, stdout=subprocess.DEVNULL)
        data = pack.read_bytes()
    write(out, "fuzz_imagefs", "tree.elfroot3", data)
    # The same records in the older forms: ELFROOT2 (no owner), ELFROOT1 (no mode).
    count, pool_end = struct.unpack_from("<QQ", data, 8)
    pool_start = 24 + count * 40
    for version, size in ((2, 32), (1, 24)):
        shift = pool_start - (24 + count * size)
        head = bytearray(b"ELFROOT%d" % version + struct.pack("<QQ", count, pool_end - shift))
        for i in range(count):
            path, offset, length = struct.unpack_from("<QQQ", data, 24 + i * 40)
            head += struct.pack("<QQQ", path - shift, offset - shift, length)
            if version == 2:
                head += data[24 + i * 40 + 24:24 + i * 40 + 28] + b"\0\0\0\0"
        write(out, "fuzz_imagefs", f"tree.elfroot{version}", bytes(head) + data[pool_start:])


ELF_PROGRAM = b"""
void _start(void) {
    __asm__ volatile("mov $60, %eax\\n xor %edi, %edi\\n syscall");
    for (;;) {}
}
"""

ELF_LIBC = b"""
#include <stdio.h>
int main(int argc, char **argv) { printf("%d %s\\n", argc, argv[0]); return 0; }
"""


def seeds_elf(out, cc):
    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        (scratch / "start.c").write_bytes(ELF_PROGRAM)
        (scratch / "libc.c").write_bytes(ELF_LIBC)
        builds = (
            ("static_pie", ["-nostdlib", "-static-pie", "-O2", "-Wl,--build-id=none", "start.c"]),
            ("pie_libc", ["-pie", "-fPIE", "-O2", "-Wl,--build-id=none", "libc.c"]),
            ("shared", ["-shared", "-fPIC", "-nostdlib", "-O2", "-Wl,--build-id=none", "start.c"]),
        )
        made = 0
        for name, arguments in builds:
            result = subprocess.run(cc.split() + arguments + ["-o", name], cwd=scratch,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            if result.returncode == 0:
                data = (scratch / name).read_bytes()
                write(out, "fuzz_elf", name, data)
                made += 1
            else:
                print(f"seeds: {cc} cannot build {name}: {result.stderr.decode(errors='replace')[:200]}")
        if not made:
            raise SystemExit(f"seeds: {cc} built no ELF program")
    write(out, "fuzz_elf", "script", b"#!/bin/sh -e\necho hello\n")
    write(out, "fuzz_elf", "script_spaces", b"#! \t/usr/bin/env  python3 -I \t\r\nprint()\n")


HTTP = {
    "length": b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Type: text/plain\r\n\r\nhello",
    "chunked": b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5;ext=1\r\nhello\r\n0\r\nX-Trailer: 1\r\n\r\n",
    "continue": b"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n",
    "range": b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/1000\r\nETag: \"x\"\r\nContent-Length: 4\r\n\r\nVMIA",
    "redirect": b"HTTP/1.1 302 Found\r\nLocation: ../other/./x%20y?q=1#f\r\nContent-Length: 0\r\n\r\n",
    "close": b"HTTP/1.0 200 OK\nServer: x\n\nbody until the end",
    "connect": b"HTTP/1.1 200 Connection established\r\nProxy-Agent: p\r\n\r\n\x16\x03\x01",
    "url": b"https://user:pass@[::1]:8443/a/b/../c?x=%41 y#frag",
}


def seeds_http(out):
    for name, data in HTTP.items():
        write(out, "fuzz_http", name, data)


def lz4_literals(data):
    """One LZ4 sequence of literals only: what any decoder must read."""
    out = bytearray()
    length = len(data)
    if length >= 15:
        out.append(0xF0)
        rest = length - 15
        while rest >= 255:
            out.append(255)
            rest -= 255
        out.append(rest)
    else:
        out.append(length << 4)
    return bytes(out) + data


def seeds_lz4(out):
    page = bytes(range(256)) * 16
    write(out, "fuzz_lz4", "literals", b"\x00\x00" + lz4_literals(page))
    # A run: four literal bytes, then a match at offset 4 for the rest of the page.
    match = 4096 - 4
    block = bytearray([0x4F]) + b"abcd" + struct.pack("<H", 4)
    rest = match - 4 - 15
    while rest >= 255:
        block.append(255)
        rest -= 255
    block.append(rest)
    write(out, "fuzz_lz4", "run", b"\x00\x00" + bytes(block))


M64 = (1 << 64) - 1


def ir_share_check(seed, data):
    """ir_jit_share_check (arch/ir/ir_jit_share_file.c)."""
    h = seed ^ (len(data) * 0x9E3779B97F4A7C15 & M64)
    for at in range(0, len(data), 8):
        word = int.from_bytes(data[at:at + 8], "little")
        h = ((h ^ word) * 0xBF58476D1CE4E5B9) & M64
        h ^= h >> 32
    h ^= h >> 29
    h = (h * 0x94D049BB133111EB) & M64
    return h ^ (h >> 32)


def ir_share_pack(words):
    """ir_jit_share_pack: a byte that names a word's bytes that are not zero, and those bytes; a
    zero word's is followed by how many more zero words follow it."""
    out = bytearray()
    at = 0
    while at < len(words):
        word = words[at]
        at += 1
        if word == 0:
            more = 0
            while at < len(words) and more < 255 and words[at] == 0:
                more += 1
                at += 1
            out += bytes([0, more])
            continue
        data = word.to_bytes(8, "little")
        out.append(sum(1 << k for k in range(8) if data[k]))
        out += bytes(b for b in data if b)
    return bytes(out)


def ir_share_file(blocks, slots):
    """A file of `blocks`, each (key of eight words, ninsns, nops, nrelocs, guest code, host code),
    for a reader whose block is 256 bytes and whose operation is 32."""
    head = struct.pack("<QQII5Q", 0x31434A4961696D76, 0, 17, 2, 1, 2, 3, 4, 5)
    blobs = bytearray()
    table = []
    for number, (key, ninsns, nops, nrelocs, orig, code) in enumerate(blocks):
        words = [number + 1] * 3 + [0] * 29 + [4] * ninsns + [0, 7, 0, 1 << 40] * nops
        packed = ir_share_pack(words) + ir_share_pack([0x100 + r for r in range(nrelocs)])
        key_bytes = struct.pack("<8Q", *key)
        body = packed + orig + code
        body += bytes(-(104 + len(body)) % 8)
        sizes = struct.pack("<8I", 104 + len(body), len(packed), ninsns, nops, len(orig), nrelocs, len(code), 0)
        check = ir_share_check(ir_share_check(0, key_bytes), sizes + body)
        table.append((ir_share_check(0x6B6579, key_bytes), len(blobs) // 8, 104 + len(body), 3 - number, number))
        blobs += key_bytes + struct.pack("<Q", check) + sizes + body
    index = [0] * slots
    for number, entry in enumerate(table):
        slot = entry[0] & 0xFFFFFFFF & (slots - 1)
        while index[slot]:
            slot = (slot + 1) & (slots - 1)
        index[slot] = number + 1
    table_bytes = b"".join(struct.pack("<QIIIHH", *entry, number & 1) for number, entry in enumerate(table))
    index_bytes = struct.pack(f"<{slots}I", *index)
    table_off = len(head) + len(blobs)
    index_off = table_off + len(table_bytes)
    total = index_off + len(index_bytes) + 128
    tail = struct.pack("<6Q8I", 0x444E454A4961696D, total, len(blobs), len(blobs), table_off, index_off,
                       len(table), len(table), slots, 384, 256, 32, 0, 0)
    tail += struct.pack("<Q", ir_share_check(ir_share_check(0, head), tail)) + bytes(40)
    return head + bytes(blobs) + table_bytes + index_bytes + tail


def seeds_ir_share(out):
    key = lambda offset, pc: (0x11, 0x2233, 0x70000, 123456789, 123456789, offset, pc, 0xB7 << 32)
    blocks = [
        (key(0x1000, 0), 2, 3, 1, bytes(range(8)), bytes(range(1, 40))),
        (key(0x1040, 0), 1, 1, 0, b"\x1f\x20\x03\xd5", b"\xc3"),
        (key(0x2000, 0x412000), 4, 9, 2, bytes(16), bytes(range(64))),
    ]
    write(out, "fuzz_ir_share", "three", ir_share_file(blocks, 16))
    # One slot's run: an index of two slots holds two keys.
    write(out, "fuzz_ir_share", "run", ir_share_file(blocks[:2], 2))
    write(out, "fuzz_ir_share", "one", ir_share_file(blocks[2:], 16))


def seeds_snapshots(out, make_snapshots):
    with tempfile.TemporaryDirectory() as scratch:
        subprocess.run([make_snapshots, scratch], check=True)
        for name in sorted(os.listdir(scratch)):
            data = (Path(scratch) / name).read_bytes()
            write(out, "fuzz_snapshot_restore", name, data)
            write(out, "fuzz_snapshot_inventory", name, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("out", type=Path)
    parser.add_argument("--snapshots", required=True, help="tests/fuzz/make_snapshots, built")
    parser.add_argument("--cc", default="cc")
    options = parser.parse_args()
    out = options.out
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory() as scratch:
        tree = Path(scratch) / "tree"
        tree.mkdir()
        make_tree(tree)
        seeds_archive(out, tree)
        seeds_imagefs(out, tree)
    seeds_elf(out, options.cc)
    seeds_http(out)
    seeds_lz4(out)
    seeds_ir_share(out)
    seeds_snapshots(out, options.snapshots)
    for harness in sorted(os.listdir(out)):
        files = os.listdir(out / harness)
        print(f"seeds: {harness}: {len(files)}")


if __name__ == "__main__":
    main()
