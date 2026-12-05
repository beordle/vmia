#!/usr/bin/env python3
"""Save and restore the shared two-process, four-thread fixture on macOS."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import tempfile
import time


HEADER = struct.Struct('<8s6I3Q7Q')
WORKER = struct.Struct('<QQ4I')
REGISTER_SIZE = struct.calcsize('<35Q2I512s')
PROCESS_SIZE = (REGISTER_SIZE + 37 * 8 + 3 * 4 + 8192 + 7) // 8 * 8 + 16 + 40
THREAD = struct.Struct(f'<{REGISTER_SIZE}x3Q2I4Q4I')
WAIT_KIND = struct.calcsize(f'<{REGISTER_SIZE}x3Q2I4Q')
HWCAP = struct.calcsize('<8s6I2Q')
IDS = re.compile(rb'session checkpoint before parent=(\d+) child=(\d+) ptid=(\d+) ctid=(\d+)\n')
RESULT = b'session baseline: TLS, shared offset, pipe, memory and wait passed\n'


def until(check, message, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.025)
    raise AssertionError(message)


def descendants(ancestor):
    rows = subprocess.check_output(['ps', '-axo', 'pid=,ppid=']).splitlines()
    children = {}
    for row in rows:
        pid, parent = map(int, row.split())
        children.setdefault(parent, []).append(pid)
    result = set()
    pending = [ancestor]
    while pending:
        direct = children.get(pending.pop(), [])
        pending.extend(direct)
        result.update(direct)
    return result


def gone(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return True
    return False


@contextmanager
def running(command, **kwargs):
    with subprocess.Popen(command, stdin=subprocess.PIPE, start_new_session=True, **kwargs) as process:
        try:
            yield process
        finally:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def read_waits(snapshot, guest_ids):
    data = snapshot.read_bytes()
    magic, version, page, workers, objects, machine, reserved, size, arena, hwcap, *_ = HEADER.unpack_from(data)
    assert (magic, version, page, workers, machine, reserved, size) == (b'VMIADSES', 1, 16384, 2, 183, 0, len(data))
    assert objects and arena and hwcap
    kinds = {}
    for index, pid in enumerate(guest_ids[:2]):
        start, end, saved_pid, parent, threads, flags = WORKER.unpack_from(data, HEADER.size + index * WORKER.size)
        assert (saved_pid, parent, threads, flags) == (pid, 1 if index == 0 else guest_ids[0], 2, 0)
        assert start + PROCESS_SIZE + THREAD.size * threads < end
        for thread in range(threads):
            offset = start + PROCESS_SIZE + thread * THREAD.size
            _, _, _, tid, reserved, _, _, _, _, kind, _, _, complete = THREAD.unpack_from(data, offset)
            assert reserved == complete == 0
            kinds[tid] = (kind, offset + WAIT_KIND)
    assert {tid: pair[0] for tid, pair in kinds.items()} == dict(zip(guest_ids, (0, 1, 2, 2))), kinds
    return data, kinds[guest_ids[-1]][1]


def check(elfrun, fixture, directory):
    root = directory / 'root'
    root.mkdir()
    binary = root / 'session-process-tree'
    shutil.copy2(fixture, binary)
    (root / 'sequence').write_bytes(b'ABCDE')
    snapshot = directory / 'session'
    options = ['--session', '--rootfs', root, snapshot, '--', '/session-process-tree']
    source_log = directory / 'source.log'
    with source_log.open('wb') as output, running(
            [elfrun, 'checkpoint', *options, '/sequence', 'pager'], stdout=output, stderr=output) as process:
        def fixture_ready():
            content = source_log.read_bytes()
            if process.poll() is not None:
                raise AssertionError((process.returncode, content))
            return content if b'session cold pages ' in content else None

        content = until(fixture_ready, 'source fixture did not reach the waits')
        ids = IDS.search(content)
        assert ids, content
        guest_ids = tuple(map(int, ids.groups()))
        assert all(0 < tid <= 0x3fffffff for tid in guest_ids), guest_ids
        def source_workers():
            pids = descendants(process.pid)
            return pids if len(pids) == 2 else None

        old = until(source_workers, 'source did not create two host workers')
        # Allow both background threads and the child main thread to enter their waits.
        time.sleep(0.1)
        process.send_signal(signal.SIGUSR2)
        assert process.wait(timeout=15) == 0, source_log.read_bytes()
        assert snapshot.is_file()
        assert all(gone(pid) for pid in old), old

    data, wait_offset = read_waits(snapshot, guest_ids)
    for flags in ([], ['--eager']):
        with running([elfrun, 'restore', options[0], *flags, *options[1:]],
                     stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            def restoring_workers():
                if process.poll() is not None:
                    raise AssertionError((process.returncode, process.stderr.read()))
                pids = descendants(process.pid)
                return pids if len(pids) == 2 else None

            new = until(restoring_workers, 'restore did not launch two new host workers')
            assert new.isdisjoint(old), (old, new)
            output, error = process.communicate(b'X', timeout=15)
            assert process.returncode == 0 and output == RESULT and not error, (process.returncode, output, error)

    for name, offset, fmt, value in (('bad-wait', wait_offset, '<I', 77), ('bad-hwcap', HWCAP, '<Q', 1 << 63)):
        corrupt = directory / name
        damaged = bytearray(data)
        struct.pack_into(fmt, damaged, offset, value)
        corrupt.write_bytes(damaged)
        bad_options = ['--session', '--rootfs', root, corrupt, '--', '/session-process-tree']
        with running([elfrun, 'restore', *bad_options], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            output, error = process.communicate(b'X', timeout=15)
            assert process.returncode == 125 and not output, (process.returncode, output, error)
    occupied = directory / 'occupied'
    marker = b'preserve existing snapshot'
    occupied.write_bytes(marker)
    occupied_options = ['--session', '--rootfs', root, occupied, '--', '/session-process-tree']
    rollback_log = directory / 'rollback.log'
    with rollback_log.open('wb') as output, running(
            [elfrun, 'checkpoint', *occupied_options, '/sequence', 'pager'], stdout=output, stderr=output) as process:
        until(lambda: b'session cold pages ' in rollback_log.read_bytes(), 'rollback fixture failed to reach its waits')
        time.sleep(0.1)
        process.send_signal(signal.SIGUSR2)
        until(lambda: b'File exists' in rollback_log.read_bytes(), 'checkpoint destination collision was not reported')
        process.communicate(b'X', timeout=15)
        assert RESULT in rollback_log.read_bytes(), rollback_log.read_bytes()
        assert occupied.read_bytes() == marker
    print('macOS session checkpoint: portable and eager restore preserved guest instructions, MAP_FIXED, pipe and both futex waits')
    print('macOS session checkpoint: invalid wait and CPU capability stopped restore; failed publication thawed the original workers')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elfrun', type=Path)
    parser.add_argument('fixture', type=Path, help='static fixed-address AArch64 build of session_process_tree.c')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vmia-macos-session-') as directory:
        check(args.elfrun.resolve(), args.fixture.resolve(), Path(directory))


if __name__ == '__main__':
    main()
