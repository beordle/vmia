#!/usr/bin/env python3
"""Writes tests/core/archive_vectors.h, the compressed inputs of tests/core/test_archive.c.

    python3 tests/core/archive_vectors.py > tests/core/archive_vectors.h

Needs gzip (Python's own) and the zstd command (for the zstd vectors). The data the vectors hold
are made by the same generator the test runs (pattern() here, pattern() there), so the test checks
every decoded byte without holding the data itself. Run it again only to change the vectors.
"""

import gzip
import io
import subprocess
import sys
import tarfile
import zlib

PATTERN_BYTES = 70000  # more than twice DEFLATE's window: matches reach back across its wrap


def pattern(size):
    """Runs copied from up to 32000 bytes back, between literals: compresses, and is not trivial."""
    out = bytearray()
    x = 2463534242
    while len(out) < size:
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        if len(out) < 64 or x % 8 == 0:
            out.append(b"abcdefgh"[(x >> 3) & 7])
            continue
        length = 4 + (x >> 4) % 60
        distance = 1 + (x >> 10) % min(len(out), 32000)
        for _ in range(length):
            if len(out) == size:
                break
            out.append(out[len(out) - distance])
    return bytes(out)


def gzip_raw(data, level, strategy=zlib.Z_DEFAULT_STRATEGY):
    compressor = zlib.compressobj(level, zlib.DEFLATED, 31, 9, strategy)
    return compressor.compress(data) + compressor.flush()


def zstd(data, *options):
    return subprocess.run(["zstd", "-q", "-c", *options], input=data, stdout=subprocess.PIPE, check=True).stdout


def small_tar():
    """A directory, a file, a symbolic link to an absolute path, a hard link, a pax long name."""
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.PAX_FORMAT) as tar:
        def add(name, kind, data=b"", link=""):
            info = tarfile.TarInfo(name)
            info.type = kind
            info.mtime = 1700000000
            info.mode = 0o755 if kind == tarfile.DIRTYPE else 0o644
            info.linkname = link
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data) if data else None)
        add("d", tarfile.DIRTYPE)
        add("d/f", tarfile.REGTYPE, b"hello\n")
        add("l", tarfile.SYMTYPE, link="/bin/busybox")
        add("h", tarfile.LNKTYPE, link="d/f")
        add("d/" + "n" * 150, tarfile.REGTYPE, b"long\n")
    return buffer.getvalue()


def emit(name, data):
    print(f"static const unsigned char {name}[{len(data)}] = {{")
    for at in range(0, len(data), 20):
        print("    " + ", ".join(f"0x{b:02x}" for b in data[at:at + 20]) + ",")
    print("};")


def main():
    print("// Written by tests/core/archive_vectors.py: do not edit; run it again.")
    print("#ifndef TESTS_CORE_ARCHIVE_VECTORS_H")
    print("#define TESTS_CORE_ARCHIVE_VECTORS_H")
    print(f"enum {{ PATTERN_BYTES = {PATTERN_BYTES} }};")
    data = pattern(PATTERN_BYTES)
    emit("pattern_gzip", gzip_raw(data, 9))
    emit("pattern_zstd", zstd(data, "-19"))
    hello = b"hello, hello, hello world\n"
    emit("hello_stored", gzip_raw(hello, 0))
    emit("hello_fixed", gzip_raw(hello, 9, zlib.Z_FIXED))
    # Two members, one after the other, as `cat a.gz b.gz` makes.
    emit("hello_two_members", gzip_raw(hello, 6) + gzip.compress(hello, mtime=0))
    # zstd with a checksum, and two frames.
    emit("hello_zstd_two_frames", zstd(hello, "--check") + zstd(hello, "--no-check"))
    tar = small_tar()
    emit("small_tar_gzip", gzip_raw(tar, 9))
    emit("small_tar_zstd", zstd(tar, "-3"))
    print("#endif")


if __name__ == "__main__":
    sys.exit(main())
