#!/usr/bin/env python3
"""Freeze and restore a Linux session with live pipe reads and futex waits."""

import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import selectors
import signal
import stat
from statistics import median
import struct
import subprocess
import tempfile
import time

from linux_checkpoint import bundle_fixture
from linux_checkpoint_bench import PAGE, cached_file_pages, prepare_cache, present_heap_pages

IDENTITIES = re.compile(rb'session checkpoint before parent=(\d+) child=(\d+) ptid=(\d+) ctid=(\d+)\n')
HEAPS = re.compile(rb'session heaps parent=([0-9a-f]+) child=([0-9a-f]+) pages=(\d+) hot=(\d+)\n')
RESULT = b'session baseline: TLS, shared offset, pipe, memory and wait passed\n'
DIRECTORY = struct.Struct('<8s6I10Q')
WORKER = struct.Struct('<QQIIII')
REGION = struct.Struct('<4Q4I')
S3_STATS = struct.Struct('<4Q')


@dataclass(frozen=True)
class SavedRun:
    threads: set[int]
    output: bytes


def run(command, env, code=0):
    result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, env=env, timeout=25)
    assert result.returncode == code, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout, result.stderr


def child_pids(pid):
    return [int(child) for child in Path(f'/proc/{pid}/task/{pid}/children').read_text().split()]


def worker_status(pid):
    return {tid.name: (tid / 'wchan').read_text().strip()
            for tid in Path(f'/proc/{pid}/task').glob('*')} | {
        child: worker_status(child) for child in child_pids(pid)
    }


@contextmanager
def live_session(command, env, pass_fds=()):
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=env, start_new_session=True, bufsize=0, pass_fds=pass_fds) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                for child in child_pids(process.pid):
                    try:
                        os.killpg(child, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate()


def wait_until(condition, what):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        try:
            if value := condition():
                return value
        except (FileNotFoundError, ValueError):
            pass
        time.sleep(0.01)
    raise AssertionError(what)


def blocked_workers(supervisor):
    root, = child_pids(supervisor)
    child, = child_pids(root)
    def guest_threads(pid):
        return {int(t.name) for t in Path(f'/proc/{pid}/task').iterdir()
                if (t / 'comm').read_text().strip() != 'vmia-s3-pager'} - {pid}
    parent_threads = guest_threads(root)
    child_threads = guest_threads(child)
    parent_thread, = parent_threads
    child_thread, = child_threads
    def channel(tid):
        return Path(f'/proc/{tid}/wchan').read_text().strip()
    if ('poll' in channel(child) and 'futex' in channel(child_thread) and 'futex' in channel(parent_thread)):
        return {root, child, parent_thread, child_thread}
    return None


def restore_command(vmia, snap, mode):
    flags = {'eager': ['--eager'], 's3': ['--pager=userfaultfd'], 'portable': ['--pager=portable']}
    return [vmia, 'restore', '--session', *flags.get(mode, []), snap]


def check_restore(vmia, snap, env, old, mode, timeout=15, cold=()):
    with live_session(restore_command(vmia, snap, mode), env) as process:
        def waiting_guests():
            if process.poll() is not None:
                raise AssertionError((process.returncode, process.stderr.read()))
            return blocked_workers(process.pid)
        try:
            tasks = wait_until(waiting_guests, 'new workers did not resume their pipe and futex waits')
        except AssertionError:
            if process.poll() is None:
                os.set_blocking(process.stderr.fileno(), False)
                raise AssertionError((process.stderr.read(), worker_status(process.pid))) from None
            raise
        assert len(tasks) == 4 and not tasks & old, (old, tasks)
        if cold:
            root, = child_pids(process.pid)
            child, = child_pids(root)
            mappings = Path(f'/proc/{child}/maps').read_text().splitlines()
            for address in cold:
                for mapping in mappings:
                    extent, permissions, *_ = mapping.split()
                    start, end = (int(value, 16) for value in extent.split('-'))
                    if start <= address < end:
                        assert permissions == '---p' and snap.name in mapping, mapping
                        break
                else:
                    raise AssertionError(f'missing cold snapshot mapping for {address:#x}')
        stdout, stderr = process.communicate(b'X', timeout=timeout)
        assert process.returncode == 0 and stdout == RESULT and not stderr, (process.returncode, stdout, stderr)


def checkpoint(vmia, snap, env, mode, failure=None, *, heap_args=()):
    destination_exists = snap.exists()
    command = [vmia, 'checkpoint', '--session', snap, '--', '/bin/probe', '/root/sequence', mode, *heap_args]
    with live_session(command, env) as process:
        with selectors.DefaultSelector() as ready:
            ready.register(process.stdout, selectors.EVENT_READ)
            assert ready.select(30), 'source did not publish the fixture identities'
        intro = process.stdout.readline() + process.stdout.readline()
        if heap_args or mode == 'pager':
            intro += process.stdout.readline()
        match = IDENTITIES.search(intro)
        assert match, intro
        old = set(map(int, match.groups()))
        assert wait_until(lambda: blocked_workers(process.pid), 'source did not block in pipe and futex') == old
        os.kill(process.pid, signal.SIGUSR2)
        if failure:
            with selectors.DefaultSelector() as ready:
                ready.register(process.stderr, selectors.EVENT_READ)
                assert ready.select(10), 'host freeze did not report the expected save error'
            line = process.stderr.readline()
            assert wait_until(lambda: blocked_workers(process.pid), 'original waits did not thaw') == old
            wait_until(lambda: not list(snap.parent.glob(f'{snap.name}.tmp.*')),
                       'failed save left a temporary image while the original workers were live')
            assert snap.exists() == destination_exists, 'failed save changed the destination'
            stdout, stderr = process.communicate(b'X', timeout=15)
            assert process.returncode == 0 and stdout == RESULT and failure in line + stderr, (stdout, line, stderr)
            return line + stderr
        try:
            process.wait(timeout=120 if heap_args else 15)
        except subprocess.TimeoutExpired as error:
            os.set_blocking(process.stderr.fileno(), False)
            raise AssertionError((mode, process.stderr.read(), snap.exists(), worker_status(process.pid))) from error
        stdout, stderr = process.communicate()
        assert process.returncode == 0 and not stdout and not stderr, (process.returncode, stdout, stderr)
        assert len(old) == 4 and not any(Path(f'/proc/{pid}').exists() for pid in old), old
        return SavedRun(old, intro)


def prepare_fixture(template, fixture, directory):
    home = directory / 'state' / 'home'
    home.mkdir(parents=True)
    (home / 'sequence').write_bytes(b'ABCDE')
    env = dict(os.environ, VMIA_HOME=str(home.parent))
    return bundle_fixture(template, fixture, directory, env), env


def check(template, fixture, directory, mpx=False):
    vmia, env = prepare_fixture(template, fixture, directory)
    output, errors = run([vmia, 'shell', '/bin/probe', '--fork-tid'], env)
    assert not output and not errors, (output, errors)
    output, errors = run([vmia, 'shell', '/bin/probe', '/root/sequence'], env)
    assert output.endswith(RESULT) and not errors, (output, errors)
    snapshot = directory / 'session'
    source = checkpoint(vmia, snapshot, env, 'checkpoint')
    assert stat.S_IMODE(snapshot.stat().st_mode) == 0o600
    for mode in ('lazy', 'eager'):
        check_restore(vmia, snapshot, env, source.threads, mode)

    portable = directory / 'portable'
    portable_workers = checkpoint(vmia, portable, env, 'pager')
    cold = re.search(rb'session cold pages ([0-9a-f]+) ([0-9a-f]+)\n', portable_workers.output)
    assert cold, portable_workers.output
    check_restore(vmia, portable, env, portable_workers.threads, 'portable',
                  cold=tuple(int(value, 16) for value in cold.groups()))

    timed = directory / 'timed'
    timed_workers = checkpoint(vmia, timed, env, 'timeout')
    time.sleep(3.1)  # let the original absolute futex deadline pass with no live worker
    for mode in ('lazy', 'eager', 'portable'):
        check_restore(vmia, timed, env, timed_workers.threads, mode, timeout=2)

    existing = directory / 'occupied'
    existing.write_bytes(b'preserve me')
    checkpoint(vmia, existing, env, 'save-fails', b'File exists')
    assert existing.read_bytes() == b'preserve me' and not list(directory.glob('*.tmp.*'))

    unsupported = directory / 'unsupported'
    errors = checkpoint(vmia, unsupported, env, 'unsupported', b'file descriptor')
    assert b' fd ' in errors and not unsupported.exists(), errors
    assert not list(directory.glob('*.tmp.*'))

    if mpx:
        mpx_snapshot = directory / 'mpx'
        mpx_workers = checkpoint(vmia, mpx_snapshot, env, 'mpx')
        for mode in ('lazy', 'eager'):
            check_restore(vmia, mpx_snapshot, env, mpx_workers.threads, mode)
        print('Linux session checkpoint: all non-default BNDREGS and BNDCSR values restored exactly')

    damaged = directory / 'bad-worker'
    data = bytearray(snapshot.read_bytes())
    assert DIRECTORY.unpack_from(data)[:2] == (b'VMIASES1', 4)
    old_format = directory / 'old-format'
    struct.pack_into('<I', data, 8, 2)
    old_format.write_bytes(data)
    output, errors = run([vmia, 'restore', '--session', old_format], env, code=125)
    assert not output and b'unsupported Linux session checkpoint format version 2' in errors, (output, errors)
    struct.pack_into('<I', data, 8, 4)
    offset, end, *_ = WORKER.unpack_from(data, DIRECTORY.size + WORKER.size)
    regions, descriptors = struct.unpack_from('<II', data, offset + 24)
    regions_start = end - descriptors * 24 - regions * REGION.size
    misaligned = directory / 'bad-payload'
    for cursor in range(regions_start, regions_start + regions * REGION.size, REGION.size):
        _, _, _, payload, _, flags, _, _ = REGION.unpack_from(data, cursor)
        if not flags & 2:  # private snapshot payload (GUEST_MAP_SHARED is bit 1)
            struct.pack_into('<Q', data, cursor + 24, payload + 1)
            misaligned.write_bytes(data)
            struct.pack_into('<Q', data, cursor + 24, payload)
            break
    assert misaligned.exists()
    struct.pack_into('<Q', data, offset, 0)  # second worker fails preparation after the group is spawned
    damaged.write_bytes(data)
    for mode in ('lazy', 'eager', 'portable'):
        for invalid in (damaged, misaligned):
            output, errors = run(restore_command(vmia, invalid, mode), dict(env, ELFRUN_TRACE='all'), code=125)
            assert not output and b'[trace:' not in errors and b'restore guest' in errors and b'before guest entry' in errors, (
                output, errors)
    print('Linux session checkpoint: mmap, eager and portable waits; portable cold-page race and MAP_FIXED; save rollback and zero guest entry on restore failure')


def first_response(vmia, path, env, mode, snapshot, source, heaps, request, stats=None):
    parent_heap, child_heap, pages, hot = heaps
    stride = pages // hot
    first = request[0] % stride
    checksum = sum(2 * (first + i * stride + 1) * 257 + 0xa1 + 0xc1 for i in range(hot))
    expected = b'session reply ' + request + b' ' + str(checksum).encode() + b'\n'

    pass_fds = ()
    if stats is not None:
        stats.truncate(S3_STATS.size)
        pass_fds = (stats.fileno(),)
        env = dict(env, VMIA_S3_STATS_FD=str(stats.fileno()))
    start = time.monotonic_ns()
    with live_session(restore_command(vmia, path, mode), env, pass_fds) as worker:
        assert worker.stdin.write(request) == len(request)
        with selectors.DefaultSelector() as ready:
            ready.register(worker.stdout, selectors.EVENT_READ)
            assert ready.select(20), 'new worker did not reply to input'
        reply = worker.stdout.readline()
        elapsed = (time.monotonic_ns() - start) / 1_000_000
        if not reply and worker.poll() is not None:
            raise AssertionError((worker.returncode, worker.stderr.read()))
        assert reply == expected, (reply, expected)
        cached = (cached_file_pages(snapshot) if stats is None else
                  S3_STATS.unpack(os.pread(stats.fileno(), S3_STATS.size, 0)))
        parent, = child_pids(worker.pid)
        child, = child_pids(parent)
        assert not {parent, child} & source.threads, (parent, child, source.threads)
        present = [present_heap_pages(pid, base, pages) for pid, base in ((parent, parent_heap), (child, child_heap))]
        for pid in (parent, child):
            maps = Path(f'/proc/{pid}/maps').read_text()
            assert (f' {path}\n' in maps) == (mode == 'lazy'), (mode, pid)
        if mode in ('lazy', 's3'):
            assert all(hot <= count < pages for count in present), present
        else:
            assert present == [pages, pages], present

        stdout, stderr = worker.communicate(b'Z', timeout=15)
        assert worker.returncode == 0 and stdout == RESULT and not stderr, (worker.returncode, stdout, stderr)
        return elapsed, cached, present


def benchmark(template, fixture, directory, args):
    if os.statvfs(directory).f_flag & os.ST_NOEXEC:
        raise RuntimeError('benchmark requires an executable snapshot mount')
    vmia, env = prepare_fixture(template, fixture, directory)
    path = directory / 'session.snapshot'
    source = checkpoint(vmia, path, env, 'benchmark', heap_args=(str(args.heap_mib), str(args.hot_pages)))
    match = HEAPS.search(source.output)
    assert match, source.output
    heaps = (int(match[1], 16), int(match[2], 16), int(match[3]), int(match[4]))
    assert heaps[2:] == (args.heap_mib * 1024 * 1024 // PAGE, args.hot_pages), heaps
    size = path.stat().st_size
    file_pages = (size + PAGE - 1) // PAGE
    host = os.uname()
    report = {
        'benchmark': 'linux_session_first_response',
        'architecture': host.machine,
        'kernel_release': host.release,
        'page_size_bytes': PAGE,
        'private_heap_mib_per_process': args.heap_mib,
        'hot_pages_per_process': args.hot_pages,
        'snapshot_size_bytes': size,
        'snapshot_file_pages': file_pages,
        'trials_per_mode_cache': args.trials,
        'clock': 'before restore CLI launch to receipt of the first verified reply to stdin',
        'file_pages': 'Linux snapshot file page cache measured by mincore; cold count includes readahead',
        'heap_pages': 'present page-table entries across both private heaps at the response boundary',
        'samples': [],
    }
    print(f'{host.machine} {host.release}, {PAGE}-byte pages, {args.trials} trials per mode/cache', flush=True)
    print(f'two {args.heap_mib} MiB heaps, {args.hot_pages} hot pages per worker, '
          f'snapshot={size / 1024**2:.2f} MiB ({file_pages} pages)', flush=True)

    caches = ('cold', 'warm') if args.cache == 'both' else (args.cache,)
    with path.open('rb') as snapshot:
        for cache in caches:
            samples = {'lazy': [], 'eager': []}
            for trial in range(args.trials):
                request = bytes([ord('a') + trial % 26])
                modes = ('lazy', 'eager') if trial % 2 == 0 else ('eager', 'lazy')
                for mode in modes:
                    before = prepare_cache(snapshot, cache, file_pages)
                    elapsed, after, present = first_response(vmia, path, env, mode, snapshot, source, heaps, request)
                    sample = {
                        'cache': cache, 'mode': mode, 'trial': trial + 1,
                        'start_to_first_verified_response_ms': elapsed,
                        'snapshot_cached_pages_before': before,
                        'snapshot_cached_pages_at_response': after,
                        'snapshot_pages_loaded_on_cold_cache': after if cache == 'cold' else None,
                        'parent_heap_pages_present': present[0],
                        'child_heap_pages_present': present[1],
                    }
                    samples[mode].append(sample)
                    report['samples'].append(sample)
                    print(f'{cache:4} {mode:5} {trial + 1:2}  response={elapsed:8.2f} ms  '
                          f'snapshot_cache={before}->{after}  heap_present={sum(present)}', flush=True)
            for mode, data in samples.items():
                times = [row['start_to_first_verified_response_ms'] for row in data]
                present = [row['parent_heap_pages_present'] + row['child_heap_pages_present'] for row in data]
                pages = [row['snapshot_cached_pages_at_response'] for row in data]
                print(f'{cache:4} {mode:5} median={median(times):.2f} ms [{min(times):.2f}, {max(times):.2f}], '
                      f'snapshot cache pages at reply={median(pages):g}, present heap pages={median(present):g}')
            if cache == 'cold':
                assert max(s['snapshot_cached_pages_at_response'] for s in samples['lazy']) < min(
                    s['snapshot_cached_pages_at_response'] for s in samples['eager'])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('--fixture', type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--mpx', action='store_true', help='also save and restore non-default MPX on x86-64')
    modes.add_argument('--mpx-unavailable', choices=('cpu', 'kernel'), help='check a saved MPX session on an unsupported host')
    parser.add_argument('--state-dir', type=Path, help='keep the test bundle and snapshots for a second boot')
    modes.add_argument('--benchmark', action='store_true', help='compare first verified responses after restoring large heaps')
    parser.add_argument('--heap-mib', type=int, default=256, help='private heap MiB per process')
    parser.add_argument('--hot-pages', type=int, default=32, help='heap pages to read per process before replying')
    parser.add_argument('--trials', type=int, default=5)
    parser.add_argument('--cache', choices=('cold', 'warm', 'both'), default='both')
    parser.add_argument('--json', type=Path, help='write benchmark samples as JSON')
    args = parser.parse_args()
    if args.benchmark and not (1 <= args.heap_mib <= 1500 and args.trials > 0 and
                               0 < args.hot_pages < args.heap_mib * 1024 * 1024 // PAGE // 2):
        parser.error('require a 1–1500 MiB heap per process, positive trials, and hot pages below half the heap')
    if args.benchmark and args.state_dir:
        parser.error('--state-dir is for the regression modes')
    if args.mpx_unavailable:
        if not args.state_dir:
            parser.error('--mpx-unavailable requires --state-dir from an earlier --mpx run')
        directory = args.state_dir.resolve()
        reason = (b'target CPU lacks required components' if args.mpx_unavailable == 'cpu' else
                  b'target kernel has not enabled required components')
        env = dict(os.environ, VMIA_HOME=str(directory / 'state'), ELFRUN_TRACE='all')
        output, errors = run([args.template.resolve(), 'restore', '--session', directory / 'mpx'], env, code=125)
        assert not output and b'[trace:' not in errors and reason in errors, (output, errors)
        print(errors.decode().strip())
        return
    if args.state_dir:
        if args.benchmark:
            parser.error('--state-dir is for regression runs')
        if not args.fixture:
            parser.error('--state-dir requires --fixture')
        args.state_dir.mkdir(parents=True, exist_ok=True)
        check(args.template.resolve(), args.fixture.resolve(), args.state_dir.resolve(), args.mpx)
        return
    with tempfile.TemporaryDirectory(prefix='vmia-session-') as root:
        directory = Path(root)
        fixture = args.fixture or directory / 'session-guest'
        if not args.fixture:
            source = Path(__file__).parent / 'fixtures' / 'session_process_tree.c'
            subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-static-pie', '-pthread',
                            '-Wall', '-Wextra', '-Werror', source, '-o', fixture], check=True)
        if args.benchmark:
            report = benchmark(args.template.resolve(), fixture.resolve(), directory, args)
            if args.json:
                args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
        else:
            check(args.template.resolve(), fixture.resolve(), directory, args.mpx)


if __name__ == '__main__':
    main()
