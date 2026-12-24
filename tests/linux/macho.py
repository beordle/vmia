#!/usr/bin/env python3
"""An arm64 Mach-O executable of a static ELF one's segments (tests/linux/darwin_bare.c), so that a
Darwin program can be made and run where there is no macOS:

    macho.py PROGRAM.elf OUT

The ELF file is linked at 16 KiB pages above BASE + 16 KiB; the Mach-O header has a segment of its own
at BASE, no dynamic linker is named, and LC_UNIXTHREAD says where the program starts."""
import struct
import sys

BASE, PAGE = 0x100000000, 0x4000


def main(source, target):
    elf = open(source, "rb").read()
    entry, phoff = struct.unpack_from("<QQ", elf, 24)
    phentsize, phnum = struct.unpack_from("<HH", elf, 54)
    segments, body = [(BASE, PAGE, 0, PAGE, 1)], b""
    for i in range(phnum):
        kind, flags, offset, vaddr, _, filesz, memsz, _ = struct.unpack_from("<IIQQQQQQ", elf, phoff + i * phentsize)
        if kind != 1 or not memsz:
            continue
        lead = vaddr % PAGE
        data = bytes(lead) + elf[offset:offset + filesz]
        # ELF's bits are X, W, R from the lowest; Mach-O's R, W, X.
        protection = (flags & 4) >> 2 | flags & 2 | (flags & 1) << 2
        segments.append((vaddr - lead, (lead + memsz + PAGE - 1) & -PAGE, PAGE + len(body), len(data), protection))
        body += data + bytes(-len(data) % PAGE)
    commands = b"".join(
        struct.pack("<II16sQQQQIIII", 0x19, 72, b"__SEG%d" % i, vaddr, size, offset, filesize, prot, prot, 0, 0)
        for i, (vaddr, size, offset, filesize, prot) in enumerate(segments))
    commands += struct.pack("<IIII", 5, 16 + 272, 6, 68) + bytes(32 * 8) + struct.pack("<QQ", entry, 0)
    header = struct.pack("<IiIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, len(segments) + 1, len(commands), 1, 0)
    with open(target, "wb") as out:
        out.write((header + commands).ljust(PAGE, b"\0") + body)


main(*sys.argv[1:])
