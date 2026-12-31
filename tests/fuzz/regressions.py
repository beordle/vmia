#!/usr/bin/env python3
"""Writes the regression inputs of tests/fuzz: each one a bug the fuzzers found, made again here.

    python3 tests/fuzz/regressions.py OUT_DIR SEEDS_DIR

OUT_DIR/HARNESS/NAME for each; an input that is a seed changed (a snapshot, say) is made from
SEEDS_DIR, what tests/fuzz/seeds.py wrote; tests/fuzz/run.sh replays them on every run (they must neither
crash nor report). Each input is built by a function that says what the bug was and where it was
fixed (runtime/refactor/54-fuzzing.md lists them all), small enough to read here.
"""

import os
import struct
import sys
from pathlib import Path

REGRESSIONS = {}


def regression(harness):
    def add(function):
        REGRESSIONS[(harness, function.__name__)] = function
        return function
    return add


# ---- snapshots (core/snapshot/snapshot.c) -----------------------------------------------------------

SNAPSHOT_REQUIRED = 1
SNAPSHOT_PAGES = 4
SNAPSHOT_COLD_PAGES = 26


def snapshot_sections(data):
    """The (offset of the payload, type, length) of each section of a snapshot stream."""
    at = 16  # the magic, the format, four reserved bytes
    while at + 16 <= len(data):
        kind, _flags, length = struct.unpack_from("<IIQ", data, at)
        yield at + 16, kind, length
        at += 16 + length
        if kind == 0:
            break


def open_snapshot(seeds):
    """The seed whose sections are none of them packed (make_snapshots.c): what is in them is where it says."""
    return (seeds / "fuzz_snapshot_restore" / "open.snap").read_bytes()


def past_mappings(seeds, kind, at):
    """open.snap with the first run of memory of section `kind`, whose address is at `at`, far past every
    mapping: its offset in the first region before it was more than the region's size, and `size -
    offset` wrapped, so the run passed for inside it."""
    data = bytearray(open_snapshot(seeds))
    for payload, section, _length in snapshot_sections(data):
        if section == kind:
            struct.pack_into("<Q", data, payload + at, 0x7FFF00000000)
            return bytes(data)
    raise SystemExit(f"regressions: open.snap has no section {kind}")


@regression("fuzz_elf")
def ia32_header(seeds):
    """The harness, not the parser: elf_machine has answered GUEST_I386 for an ELFCLASS32 EM_386
    header since IA-32 programs run (core/task/elf.c), and fuzz_elf still asserted x86-64 or
    AArch64. The input the fuzzer found, which now also plans as IA-32."""
    del seeds
    return bytes.fromhex(
        "7f454c46010100000000006474 40f5520401030050 2f00000000000000 922800 12e7ededed ffffffff 0100000000000800000000 00".replace(" ", ""))


@regression("fuzz_snapshot_restore")
def pages_outside_mappings(seeds):
    """restore_pages (core/snapshot/snapshot.c): a run of pages that starts past the end of a
    mapping wrapped `region.size - (start - region.start)` and was written wherever it said, which
    on Linux is the worker's own memory. Fixed by region_holds."""
    return past_mappings(seeds, SNAPSHOT_PAGES, 0)


@regression("fuzz_snapshot_restore")
def cold_pages_outside_mappings(seeds):
    """restore_from: the same wrap, for a run that the table of cold pages names, after their number."""
    return past_mappings(seeds, SNAPSHOT_COLD_PAGES, 4)


SNAPSHOT_TMPFS = 12
NOTES = b"first line\nsecond line\n"  # the file make_snapshots.c leaves in the world's tmpfs


def notes_file(seeds, size, run):
    """open.snap with its tmpfs file /notes saying it is `size` bytes long and its one run of bytes
    `run` long: put_node writes the file's size, then (offset, length, bytes) for each run."""
    data = bytearray(open_snapshot(seeds))
    for payload, section, length in snapshot_sections(data):
        if section == SNAPSHOT_TMPFS:
            at = data.find(NOTES, payload, payload + length)
            if at < 0:
                break
            assert struct.unpack_from("<QQQ", data, at - 24) == (len(NOTES), 0, len(NOTES))
            struct.pack_into("<QQQ", data, at - 24, size, 0, run)
            return bytes(data)
    raise SystemExit("regressions: open.snap has no tmpfs file /notes")


@regression("fuzz_snapshot_restore")
def tmpfs_file_of_terabytes(seeds):
    """restore_contents (core/fs/tmpfs.c): a file of 6 TiB that holds 23 bytes. resize() zeroed
    what the file grew by, every byte of it, through a view of the whole object: more than the
    fuzzer's 10 seconds (AddressSanitizer checked the 6 TiB first), and on a real host as many
    pages of memory. What an object grows by reads as zero already (core/host_memory.h): fixed by
    zero_tail, which zeroes only what the object held before. The file restores, sparse."""
    return notes_file(seeds, 0x05FFFFFF0017, len(NOTES))


@regression("fuzz_snapshot_restore")
def tmpfs_run_past_the_snapshot(seeds):
    """restore_contents: a run of 98 GiB inside that file, where the section holds 256 bytes.
    snapshot_get_bytes zeroed the whole run when the input ran out, 98 GiB of the file's object.
    Fixed by restore_bytes, which takes the run's bytes from the input or fails before writing
    (found by check F on CI as a timeout, with the size above)."""
    return notes_file(seeds, 0x05FFFFFF0017, 0x1700000000)


def after_header(seeds, section):
    """open.snap with `section` (its 16-byte head and payload) put right after the header's."""
    data = open_snapshot(seeds)
    payload, kind, length = next(snapshot_sections(data))
    assert kind == 1, "a snapshot starts with its header"
    return data[:payload + length] + section + data[payload + length:]


SNAPSHOT_PROCESS_TABLE = 6


@regression("fuzz_snapshot_restore")
def empty_process_table(seeds):
    """snapshot_get_view (core/snapshot/snapshot.c): a section of no bytes is read, when the
    snapshot is streamed, from a reader over no buffer at all, and its empty view was NULL plus
    nothing, which UndefinedBehaviorSanitizer reports. An empty view of no bytes is now a view."""
    return after_header(seeds, struct.pack("<IIQ", SNAPSHOT_PROCESS_TABLE, 0, 0))


@regression("fuzz_snapshot_restore")
def cold_pages_of_millions(seeds):
    """restore_cold_pages (format 2's table of the same memory, restore_lazy_toc): the count of entries
    was believed before the record was asked whether it holds them, and 0x0D000001 entries of 32 bytes
    is 6.5 GiB to allocate. Fixed: a count the record's bytes cannot hold, 21 an entry, is damage."""
    return after_header(seeds, struct.pack("<IIQI", SNAPSHOT_COLD_PAGES, SNAPSHOT_REQUIRED, 4, 0x0D000001))


SNAPSHOT_CLOCK = 2


@regression("fuzz_snapshot_restore")
def clock_before_time(seeds):
    """kernel_clock_restore (core/task/clock.c): a guest's monotonic time near INT64_MIN overflowed when the
    host's was taken from it. Fixed by restore_clock: a time before the clock's start is damage."""
    data = bytearray(open_snapshot(seeds))
    for payload, section, _length in snapshot_sections(data):
        if section == SNAPSHOT_CLOCK:
            struct.pack_into("<q", data, payload, -(1 << 63))
            return bytes(data)
    raise SystemExit("regressions: open.snap has no clock")


# ---- archives (core/util/tar.c) ---------------------------------------------------------------------


@regression("fuzz_archive")
def pax_record_of_no_length(seeds):
    """pax_records: a record that said it is 0 bytes long passed for one that ends in a newline when
    the byte before it was one, the last of the record before; its key then ran from behind its
    length to before its start, and the search for the '=' read all memory after it."""
    del seeds
    records = b"10 uid=12\n" + b"0 path=a\n"
    header = bytearray(512)
    header[0:1] = b"x"
    header[100:108] = b"0000644\0"
    header[124:136] = b"%011o\0" % len(records)
    header[148:156] = b" " * 8
    header[156:157] = b"x"
    header[257:265] = b"ustar\00000"
    header[148:156] = b"%06o\0 " % sum(header)
    return bytes(header) + records.ljust(512, b"\0")


def main():
    out = Path(sys.argv[1])
    seeds = Path(sys.argv[2])
    for (harness, name), function in sorted(REGRESSIONS.items()):
        (out / harness).mkdir(parents=True, exist_ok=True)
        (out / harness / name).write_bytes(function(seeds))
    print(f"regressions: {len(REGRESSIONS)} inputs")


if __name__ == "__main__":
    main()
