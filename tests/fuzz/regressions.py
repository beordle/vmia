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

SNAPSHOT_PAGES = 4
SNAPSHOT_PAGES_COMPRESSED = 22


def snapshot_sections(data):
    """The (offset of the payload, type, length) of each section of a snapshot stream."""
    at = 16  # the magic, the format, four reserved bytes
    while at + 16 <= len(data):
        kind, _flags, length = struct.unpack_from("<IIQ", data, at)
        yield at + 16, kind, length
        at += 16 + length
        if kind == 0:
            break


def pages_past_mappings(seed, kind):
    data = bytearray(seed.read_bytes())
    for payload, section, _length in snapshot_sections(data):
        if section == kind:
            # Far past every mapping: the run's offset in the first region before it was more than
            # the region's size, and `size - offset` wrapped, so the run passed for inside it.
            struct.pack_into("<Q", data, payload, 0x7FFF00000000)
            return bytes(data)
    raise SystemExit(f"regressions: {seed} has no section {kind}")


@regression("fuzz_snapshot_restore")
def pages_outside_mappings(seeds):
    """restore_pages (core/snapshot/snapshot.c): a run of pages that starts past the end of a
    mapping wrapped `region.size - (start - region.start)` and was written wherever it said, which
    on Linux is the worker's own memory. Fixed by region_holds."""
    return pages_past_mappings(seeds / "fuzz_snapshot_restore" / "plain.snap", SNAPSHOT_PAGES)


@regression("fuzz_snapshot_restore")
def compressed_pages_outside_mappings(seeds):
    """restore_pages_compressed: the same wrap, for a compressed run (lz4 seed)."""
    return pages_past_mappings(seeds / "fuzz_snapshot_restore" / "lz4.snap", SNAPSHOT_PAGES_COMPRESSED)


def main():
    out = Path(sys.argv[1])
    seeds = Path(sys.argv[2])
    for (harness, name), function in sorted(REGRESSIONS.items()):
        (out / harness).mkdir(parents=True, exist_ok=True)
        (out / harness / name).write_bytes(function(seeds))
    print(f"regressions: {len(REGRESSIONS)} inputs")


if __name__ == "__main__":
    main()
