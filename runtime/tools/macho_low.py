#!/usr/bin/env python3
"""Give the x86_64 vmia the layout an x86-64 guest's low addresses need, in place, before it is signed.

    python3 runtime/tools/macho_low.py FILE           # rewrite FILE
    python3 runtime/tools/macho_low.py --check FILE   # exit 0 when FILE has the layout, else say why

FILE is a thin x86_64 Mach-O executable linked as a linker links one by default: a page zero of
4 GiB (__PAGEZERO), its image above it (__TEXT at 0x100000000), position-independent (MH_PIE). An
x86-64 guest wants its own addresses below 4 GiB (a program linked at 0x400000 or 0x1000000,
MAP_32BIT, a snapshot's mappings), and the default layout gives none, so FILE becomes:

- __PAGEZERO of one page (as -pagezero_size 0x1000 would make it);
- a segment __VMIALOW over [0x10000, the image), no access and nothing from the file, which the
  kernel maps as it loads FILE, before dyld or anything else of the host's places memory: so the
  host's first allocations (malloc's metadata, Rosetta's translations) go above 4 GiB, and
  host/darwin/memory_x86_64.c turns the segment into the guest's reservation as the slice starts;
- not position-independent (MH_PIE cleared): XNU slides a PIE executable's page zero with it, by up
  to 256 MiB, and raises the lowest address the process may map to its end (bsd/kern/mach_loader.c,
  "For PIE, extend page zero rather than moving it"), so a slid image takes the guest's low
  addresses whatever the image's own address. Without the slide the image stays where it is linked,
  at 4 GiB, and its rebases are no-ops.

No address in the image changes, so no pointer, symbol or offset in it needs rewriting. What does
change is the index of each segment after __PAGEZERO, one more with __VMIALOW before them (in order
of address, as dyld and codesign expect segments, __LINKEDIT last): the dyld information's rebase
and bind opcodes name a segment by its index (REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB and
BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB, the index in the opcode's low four bits), and each of those
is renumbered in place, so that no stream changes length (the lazy stubs hold offsets into theirs).
A file with chained fixups (LC_DYLD_CHAINED_FIXUPS), whose tables are per segment, is refused: link
it with -no_fixup_chains (build_macos_rosetta.sh). The new load command goes into the room the
linker left after the load commands (-headerpad), and the file must be signed afterwards (a
signature already there no longer matches). refactor/06-hosts.md section 6.4.7 says why; check G runs it on the x86_64 vmia it links.
"""

import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_X86_64 = 0x01000007
MH_EXECUTE = 2
MH_PIE = 0x200000
LC_SEGMENT_64 = 0x19
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
LC_DYLD_CHAINED_FIXUPS = 0x80000034
SEGMENT_SIZE = 72
SECTION_SIZE = 80
PAGE_ZERO = 0x1000
LOW_START = 0x10000
IMAGE_AT = 0x100000000
NAME = b"__VMIALOW"


def commands(data):
    """The header's flags, and each load command: (offset, cmd, cmdsize)."""
    if len(data) < 32:
        raise ValueError("too short for a Mach-O header")
    magic, cpu, _, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<IiIIIIII", data, 0)
    if magic != MH_MAGIC_64 or cpu & 0xFFFFFFFF != CPU_TYPE_X86_64 or filetype != MH_EXECUTE:
        raise ValueError("not a thin x86_64 Mach-O executable")
    found, offset = [], 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        if size < 8 or offset + size > 32 + sizeofcmds:
            raise ValueError("damaged load commands")
        found.append((offset, cmd, size))
        offset += size
    return flags, sizeofcmds, found


def segments(data, found):
    """name -> (offset of its command, vmaddr, vmsize)."""
    result = {}
    for offset, cmd, _ in found:
        if cmd == LC_SEGMENT_64:
            name = bytes(data[offset + 8:offset + 24]).rstrip(b"\0")
            vmaddr, vmsize = struct.unpack_from("<QQ", data, offset + 24)
            result[name] = (offset, vmaddr, vmsize)
    return result


def first_section_offset(data, found):
    """Where the first bytes of a section lie in the file: the load commands may grow up to there."""
    lowest = len(data)
    for offset, cmd, _ in found:
        if cmd != LC_SEGMENT_64:
            continue
        nsects = struct.unpack_from("<I", data, offset + 64)[0]
        for index in range(nsects):
            at = offset + SEGMENT_SIZE + index * SECTION_SIZE
            size, file_offset = struct.unpack_from("<QI", data, at + 40)
            flags = struct.unpack_from("<I", data, at + 64)[0]
            if size and file_offset and flags & 0xFF not in (1, 0xC, 0x12):  # zero fill: no bytes
                lowest = min(lowest, file_offset)
    return lowest


def uleb(data, at, end):
    """Where the ULEB128 at `at` ends."""
    while at < end:
        at += 1
        if not data[at - 1] & 0x80:
            return at
    raise ValueError("an opcode stream ends in a number")


def segment_references(data, start, size, bind, lazy, renumber):
    """The segment index of each SET_SEGMENT_AND_OFFSET_ULEB of the opcode stream [start, start + size),
    in order; with `renumber`, each that is 1 or more is made one more, in place."""
    found, at, end = [], start, start + size

    def segment(opcode, immediate):
        found.append(immediate)
        if renumber and immediate >= 1:
            if immediate == 0x0F:
                raise ValueError("a segment index too large to renumber")
            data[at - 1] = opcode | (immediate + 1)

    while at < end:
        byte = data[at]
        opcode, immediate = byte & 0xF0, byte & 0x0F
        at += 1
        if opcode == 0x00:  # DONE: the end of a rebase or bind stream, of one entry of a lazy one
            if not lazy:
                break
            continue
        if not bind:
            if opcode == 0x20:  # REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB
                segment(opcode, immediate)
                at = uleb(data, at, end)
            elif opcode in (0x30, 0x60, 0x70):  # ADD_ADDR_ULEB, DO_REBASE_ULEB_TIMES, _ADD_ADDR_ULEB
                at = uleb(data, at, end)
            elif opcode == 0x80:  # DO_REBASE_ULEB_TIMES_SKIPPING_ULEB
                at = uleb(data, uleb(data, at, end), end)
            elif opcode not in (0x10, 0x40, 0x50):  # SET_TYPE_IMM, ADD_ADDR_IMM_SCALED, DO_REBASE_IMM_TIMES
                raise ValueError(f"an unknown rebase opcode {byte:#x}")
            continue
        if opcode == 0x70:  # BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB
            segment(opcode, immediate)
            at = uleb(data, at, end)
        elif opcode in (0x20, 0x60, 0x80, 0xA0):  # DYLIB_ORDINAL_ULEB, ADDEND_SLEB, ADD_ADDR_ULEB, DO_BIND_ADD_ADDR_ULEB
            at = uleb(data, at, end)
        elif opcode == 0xC0:  # DO_BIND_ULEB_TIMES_SKIPPING_ULEB
            at = uleb(data, uleb(data, at, end), end)
        elif opcode == 0x40:  # SET_SYMBOL_TRAILING_FLAGS_IMM: a C string
            name_end = data.find(b"\0", at, end)
            if name_end < 0:
                raise ValueError("a bind opcode stream ends in a name")
            at = name_end + 1
        elif opcode not in (0x10, 0x30, 0x50, 0x90, 0xB0):  # ORDINAL_IMM, SPECIAL_IMM, TYPE_IMM, DO_BIND, _IMM_SCALED
            raise ValueError(f"an unknown bind opcode {byte:#x}")
    return found


def fixup_segments(data, renumber=False):
    """The name of the segment each rebase and bind opcode names, stream by stream (the segments
    counted as dyld counts them: every LC_SEGMENT_64, in order); with `renumber`, the indices from 1
    are made one more first, for a segment about to go before them."""
    _, _, found = commands(data)
    names = [bytes(data[offset + 8:offset + 24]).rstrip(b"\0") for offset, cmd, _ in found if cmd == LC_SEGMENT_64]
    streams = []
    for offset, cmd, _ in found:
        if cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
            fields = struct.unpack_from("<10I", data, offset + 8)
            for index, (bind, lazy) in enumerate(((0, 0), (1, 0), (1, 0), (1, 1))):
                stream, size = fields[2 * index], fields[2 * index + 1]
                if stream + size > len(data):
                    raise ValueError("an opcode stream lies past the end of the file")
                indices = segment_references(data, stream, size, bind, lazy, renumber)
                if any(i >= len(names) for i in indices):
                    raise ValueError("an opcode names a segment there is not")
                streams.append([names[i] for i in indices])
    return streams


def check(data):
    """None when data has the layout, else what it lacks."""
    flags, _, found = commands(data)
    named = segments(data, found)
    if flags & MH_PIE:
        return "position-independent (MH_PIE)"
    if b"__PAGEZERO" not in named or named[b"__PAGEZERO"][1:] != (0, PAGE_ZERO):
        return "page zero is not one page"
    if NAME not in named or b"__TEXT" not in named:
        return f"no {NAME.decode()} segment"
    text = named[b"__TEXT"][1]
    if named[NAME][1:] != (LOW_START, text - LOW_START) or text < IMAGE_AT:
        return f"{NAME.decode()} is not [{LOW_START:#x}, the image) with the image at or above 4 GiB"
    return None


def rewrite(data):
    data = bytearray(data)
    if check(data) is None:
        return bytes(data)
    flags, sizeofcmds, found = commands(data)
    named = segments(data, found)
    if b"__PAGEZERO" not in named or b"__TEXT" not in named or NAME in named:
        raise ValueError("expected __PAGEZERO and __TEXT, and no " + NAME.decode())
    zero_at, zero_address, zero_size = named[b"__PAGEZERO"]
    text = named[b"__TEXT"][1]
    if zero_address != 0 or text < IMAGE_AT or zero_size > text:
        raise ValueError(f"expected a page zero from 0 and the image at or above 4 GiB (__TEXT at {text:#x})")
    end = 32 + sizeofcmds
    if first_section_offset(data, found) - end < SEGMENT_SIZE:
        raise ValueError("no room after the load commands for one more (link with -headerpad)")
    if any(data[end:end + SEGMENT_SIZE]):
        raise ValueError("the room after the load commands is not empty")
    if any(cmd == LC_DYLD_CHAINED_FIXUPS for _, cmd, _ in found):
        raise ValueError("chained fixups (link with -no_fixup_chains)")
    if [offset for offset, cmd, _ in found if cmd == LC_SEGMENT_64][0] != zero_at:
        raise ValueError("__PAGEZERO is not the first segment")
    # The segments after page zero each move one index up, before any command moves.
    before = fixup_segments(data)
    fixup_segments(data, renumber=True)
    # Page zero of one page; the reservation's command right after it, the others moved down.
    struct.pack_into("<Q", data, zero_at + 32, PAGE_ZERO)
    after = zero_at + struct.unpack_from("<I", data, zero_at + 4)[0]
    # No access now (initprot), any later (maxprot), as the reservation it becomes.
    segment = struct.pack("<II16sQQQQiiII", LC_SEGMENT_64, SEGMENT_SIZE, NAME, LOW_START, text - LOW_START,
                          0, 0, 7, 0, 0, 0)
    data[after:end + SEGMENT_SIZE] = segment + data[after:end]
    ncmds = len(found) + 1
    struct.pack_into("<III", data, 16, ncmds, sizeofcmds + SEGMENT_SIZE, flags & ~MH_PIE)
    why = check(data)
    if why:
        raise ValueError("rewritten, yet " + why)
    if fixup_segments(data) != before:
        raise ValueError("rewritten, yet its rebases and binds name other segments than before")
    return bytes(data)


def main(argv):
    if len(argv) == 3 and argv[1] == "--check":
        with open(argv[2], "rb") as file:
            why = check(file.read())
        if why:
            print(f"{argv[2]}: {why}", file=sys.stderr)
            return 1
        return 0
    if len(argv) != 2:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    with open(argv[1], "rb") as file:
        data = file.read()
    out = rewrite(data)
    if out != data:
        with open(argv[1], "wb") as file:
            file.write(out)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except (OSError, ValueError, struct.error) as error:
        print(f"macho_low.py: {error}", file=sys.stderr)
        sys.exit(1)
