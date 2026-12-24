#!/usr/bin/env python3
"""A Mach-O arm64 executable of a static AArch64 ELF one, for tests/linux/darwin_calls.c.

  macho_static.py ELF MACHO

The ELF file's loaded segments become the Mach-O file's, which starts in an LC_UNIXTHREAD at the
same entry: no dyld. No two of its segments may share a page of 16 KiB, and the page before the first
must be free, for the Mach-O header.
"""
import struct
import sys

PAGE = 16384


def main() -> int:
    data = open(sys.argv[1], "rb").read()
    if data[:4] != b"\x7fELF":
        sys.exit("macho_static: not an ELF file")
    entry, table = struct.unpack_from("<QQ", data, 24)
    count = struct.unpack_from("<H", data, 56)[0]
    loads = []
    for i in range(count):
        kind, flags, offset, address, _, filled, size, _ = struct.unpack_from("<IIQQQQQQ", data, table + 56 * i)
        if kind == 1 and size:
            lead = address % PAGE
            loads.append((address - lead, size + lead, b"\0" * lead + data[offset:offset + filled], (flags & 4) >> 2 | flags & 2 | (flags & 1) << 2))

    def segment(name, address, size, offset, filled, access):
        return struct.pack("<II16sQQQQiiII", 0x19, 72, name, address, size, offset, filled, access, access, 0, 0)

    body, commands = bytearray(), []
    for address, size, content, access in loads:
        offset = PAGE + len(body)
        commands.append(segment(b"__DATA" if access & 2 else b"__CODE", address, size, offset, len(content), access))
        body += content + b"\0" * (-len(content) % PAGE)
    commands.insert(0, segment(b"__TEXT", loads[0][0] - PAGE, PAGE, 0, PAGE, 1))
    # LC_UNIXTHREAD: ARM_THREAD_STATE64, whose 33rd word is the program counter.
    state = struct.pack("<33Q2I", *[0] * 32, entry, 0, 0)
    commands.append(struct.pack("<4I", 5, 16 + len(state), 6, len(state) // 4) + state)
    text = b"".join(commands)
    header = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, len(commands), len(text), 1, 0) + text
    with open(sys.argv[2], "wb") as out:
        out.write(header + b"\0" * (PAGE - len(header)) + body)
    return 0


if __name__ == "__main__":
    sys.exit(main())
