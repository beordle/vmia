#!/usr/bin/env python3
"""Writes five_corpus.h for five.c's zstd workloads (README.md, "Same source, five ways").

    five_corpus.py OUT.h

The corpus is the vendored Zstandard sources themselves (runtime/third_party/zstd/lib, every file in
path order: real text, the same on every machine, its tree hash pinned in UPSTREAM.txt), compressed
at level 19 with a content checksum by the `zstandard` Python package at the version
five-requirements.txt pins, so the frame each way decompresses is the same bytes everywhere.
"""

import hashlib
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
LIB = HERE.parent.parent / 'runtime/third_party/zstd/lib'
LEVEL = 19


def corpus():
    return b''.join(path.read_bytes() for path in sorted(p for p in LIB.rglob('*') if p.is_file()))


def main(argv):
    if len(argv) != 2:
        raise SystemExit('usage: five_corpus.py OUT.h')
    try:
        import zstandard
    except ImportError:
        raise SystemExit('five_corpus: needs the zstandard package (pip install --require-hashes -r '
                         'tests/perf/five-requirements.txt)')
    data = corpus()
    frame = zstandard.ZstdCompressor(level=LEVEL, write_checksum=True, write_content_size=True).compress(data)
    lines = [f'// Written by tests/perf/five_corpus.py: runtime/third_party/zstd/lib ({len(data)} bytes, sha256',
             f'// {hashlib.sha256(data).hexdigest()}) at zstd level {LEVEL} by zstandard {zstandard.__version__}',
             f'// ({len(frame)} bytes, sha256 {hashlib.sha256(frame).hexdigest()}).',
             f'#define FIVE_CORPUS_SIZE {len(data)}u',
             'static const unsigned char five_frame[] = {']
    for i in range(0, len(frame), 24):
        lines.append(' ' + ''.join(f' {b},' for b in frame[i:i + 24]))
    lines.append('};')
    Path(argv[1]).write_text('\n'.join(lines) + '\n')
    print(f'five_corpus: {len(data)} bytes -> {len(frame)} bytes, sha256 {hashlib.sha256(frame).hexdigest()}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
