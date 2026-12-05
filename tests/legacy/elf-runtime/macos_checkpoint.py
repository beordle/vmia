#!/usr/bin/env python3
"""Exercise a standalone macOS worker's local ARM64 guest checkpoint."""

import argparse
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile


def invoke(elfrun, mode, snapshot, elf, *args, input_bytes=b''):
    return subprocess.run([elfrun, mode, snapshot, '--', elf, *args],
                          input=input_bytes, capture_output=True, timeout=20)


def check(elfrun, elf, directory):
    snapshot = directory / 'checkpoint.bin'
    saved = invoke(elfrun, 'checkpoint', snapshot, elf)
    assert saved.returncode == 0 and not saved.stderr, saved
    old_pid, heap = struct.unpack('<QQ', saved.stdout)
    assert stat.S_IMODE(snapshot.stat().st_mode) == 0o600
    original = snapshot.read_bytes()
    assert original.startswith(b'VMIADCP2'), original[:8]

    pids = {old_pid}
    for _ in range(5):
        restored = invoke(elfrun, 'restore', snapshot, elf, input_bytes=b'x')
        assert restored.returncode == 0 and not restored.stderr, restored
        pid, address = struct.unpack('<QQ', restored.stdout)
        assert pid not in pids and address == heap, (pid, address, old_pid, heap)
        pids.add(pid)

    duplicate = invoke(elfrun, 'checkpoint', snapshot, elf)
    assert duplicate.returncode == 125 and b'publish checkpoint' in duplicate.stderr, duplicate
    assert snapshot.read_bytes() == original

    skipped = directory / 'skipped.bin'
    missed = invoke(elfrun, 'checkpoint', skipped, elf, 'exit-before-checkpoint')
    assert missed.returncode == 125 and b'exited before saving' in missed.stderr and not skipped.exists(), missed

    truncated = directory / 'truncated.bin'
    truncated.write_bytes(original[:-1])
    invalid = invoke(elfrun, 'restore', truncated, elf, input_bytes=b'x')
    assert invalid.returncode == 125 and not invalid.stdout and b'restore checkpoint' in invalid.stderr, invalid

    different = directory / 'copied-elf'
    shutil.copyfile(elf, different)
    invalid = invoke(elfrun, 'restore', snapshot, different, input_bytes=b'x')
    assert invalid.returncode == 125 and not invalid.stdout and b'restore checkpoint' in invalid.stderr, invalid
    assert not list(directory.glob('*.tmp.*'))
    print('macOS checkpoint: five new workers retried a cold load, replaced a cold mapping, and read stdin into a cold page')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elfrun', type=Path)
    parser.add_argument('probe', type=Path, help='ARM64 static PIE built from fixtures/checkpoint_macos.S')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vmia-macos-checkpoint-') as root:
        check(args.elfrun.resolve(), args.probe.resolve(), Path(root))


if __name__ == '__main__':
    main()
