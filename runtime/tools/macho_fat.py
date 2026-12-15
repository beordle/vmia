#!/usr/bin/env python3
"""Join thin 64-bit Mach-O executables into one universal (fat) executable, as Apple's lipo -create.

    python3 runtime/tools/macho_fat.py OUTPUT THIN...
    python3 runtime/tools/macho_fat.py --archs FILE     # its slices' CPUs, as lipo -archs says them

The release's macOS vmia is one file with an arm64 and an x86_64 slice (tools/build_macos_cross.sh,
refactor/06-hosts.md section 6.4.7). Each slice is signed before it is joined: a slice's code
signature covers the slice alone, with offsets from its own start, so placing it whole in a fat file
keeps it valid, and codesign --verify checks each one.

The format (<mach-o/fat.h>): a big-endian fat_header (FAT_MAGIC, the number of slices), then one
fat_arch per slice (CPU type, subtype, offset, size, alignment as a power of two), then the slices,
each at an offset that is a multiple of 16 KiB, the page of Apple Silicon (lipo aligns an arm64
slice so; an x86_64 one it aligns to 4 KiB, which 16 KiB also is). Slices go in order of CPU type,
x86_64 before arm64, as lipo writes them. Only 32-bit offsets (FAT_MAGIC, not FAT_MAGIC_64): each
slice and the whole file must be under 4 GiB.
"""

import os
import struct
import sys

FAT_MAGIC = 0xCAFEBABE
MH_MAGIC_64 = 0xFEEDFACF
ALIGN = 14  # 2**14 = 16 KiB
NAMES = {0x01000007: "x86_64", 0x0100000C: "arm64"}


def thin(path):
    """The CPU type and subtype of a thin 64-bit little-endian Mach-O file, and its bytes."""
    with open(path, "rb") as file:
        data = file.read()
    if len(data) < 32:
        raise ValueError(f"{path}: too short for a Mach-O header")
    magic, cpu, subtype = struct.unpack_from("<IiI", data, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f"{path}: not a thin 64-bit Mach-O file (magic {magic:#x})")
    return cpu & 0xFFFFFFFF, subtype, data


def fat(slices):
    """The bytes of a fat file holding `slices`: (cpu, subtype, data) each, CPU types distinct."""
    slices = sorted(slices, key=lambda item: item[0])
    cpus = [cpu for cpu, _, _ in slices]
    if len(set(cpus)) != len(cpus):
        raise ValueError("two slices of one CPU type")
    unit = 1 << ALIGN
    header = struct.pack(">II", FAT_MAGIC, len(slices))
    offset = len(header) + 20 * len(slices)
    entries, layout = [], []
    for cpu, subtype, data in slices:
        offset = (offset + unit - 1) // unit * unit
        entries.append(struct.pack(">IIIII", cpu, subtype, offset, len(data), ALIGN))
        layout.append((offset, data))
        offset += len(data)
    if offset >= 1 << 32:
        raise ValueError("a fat file of 4 GiB or more needs FAT_MAGIC_64")
    out = bytearray(header + b"".join(entries))
    for start, data in layout:
        out += bytes(start - len(out))
        out += data
    return bytes(out)


def slices(data):
    """The slices of a fat file's bytes, (cpu, subtype, bytes) each, in its order; a thin file is one."""
    if len(data) >= 4 and struct.unpack_from("<I", data, 0)[0] == MH_MAGIC_64:
        cpu, subtype = struct.unpack_from("<iI", data, 4)
        return [(cpu & 0xFFFFFFFF, subtype, data)]
    if len(data) < 8 or struct.unpack_from(">I", data, 0)[0] != FAT_MAGIC:
        raise ValueError("neither a fat nor a thin 64-bit Mach-O file")
    count = struct.unpack_from(">I", data, 4)[0]
    if 8 + 20 * count > len(data):
        raise ValueError("a fat header longer than the file")
    found = []
    for index in range(count):
        cpu, subtype, offset, size, align = struct.unpack_from(">IIIII", data, 8 + 20 * index)
        if offset + size > len(data) or offset % (1 << align):
            raise ValueError(f"slice {index}: outside the file or not aligned to 2**{align}")
        piece = data[offset:offset + size]
        if struct.unpack_from("<I", piece, 0)[0] != MH_MAGIC_64:
            raise ValueError(f"slice {index}: not a 64-bit Mach-O file")
        found.append((cpu, subtype, piece))
    return found


def main(argv):
    if len(argv) == 3 and argv[1] == "--archs":
        try:
            with open(argv[2], "rb") as file:
                print(" ".join(NAMES.get(cpu, hex(cpu)) for cpu, _, _ in slices(file.read())))
        except (OSError, ValueError) as error:
            print(f"macho_fat.py: {argv[2]}: {error}", file=sys.stderr)
            return 1
        return 0
    if len(argv) < 3:
        print("usage: python3 runtime/tools/macho_fat.py OUTPUT THIN... | --archs FILE", file=sys.stderr)
        return 2
    output, inputs = argv[1], argv[2:]
    try:
        data = fat([thin(path) for path in inputs])
    except (OSError, ValueError) as error:
        print(f"macho_fat.py: {error}", file=sys.stderr)
        return 1
    temporary = f"{output}.tmp"
    with open(temporary, "wb") as file:
        file.write(data)
    os.chmod(temporary, 0o755)
    os.replace(temporary, output)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
