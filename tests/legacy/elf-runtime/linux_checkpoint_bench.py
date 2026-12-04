#!/usr/bin/env python3
"""Measure local Linux checkpoint restore up to the first interactive output."""

import argparse
import ctypes
from dataclasses import dataclass
import json
import mmap
import os
from pathlib import Path
import re
import select
from statistics import median
import struct
import subprocess
import tempfile
import time

from linux_checkpoint import build_fixture, bundle_fixture, run


PAGE = os.sysconf('SC_PAGE_SIZE')
LIBC = ctypes.CDLL(None, use_errno=True)
LIBC.mincore.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_ubyte))
LIBC.mincore.restype = ctypes.c_int


def cached_file_pages(snapshot):
    size = os.fstat(snapshot.fileno()).st_size
    vec = (ctypes.c_ubyte * ((size + PAGE - 1) // PAGE))()
    with mmap.mmap(snapshot.fileno(), size, access=mmap.ACCESS_COPY) as mapping:
        address = ctypes.addressof(ctypes.c_char.from_buffer(mapping))
        if LIBC.mincore(address, size, vec):
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error))
    return sum(byte & 1 for byte in bytes(vec))


def present_heap_pages(pid, base, pages):
    with open(f'/proc/{pid}/pagemap', 'rb', buffering=0) as pagemap:
        pagemap.seek((base // PAGE) * 8)
        entries = pagemap.read(pages * 8)
    assert len(entries) == pages * 8, (len(entries), pages)
    return sum(entry >> 63 for (entry,) in struct.iter_unpack('=Q', entries))


def prepare_cache(snapshot, cache, file_pages):
    if cache == 'cold':
        os.posix_fadvise(snapshot.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    else:
        snapshot.seek(0)
        while snapshot.read(4 * 1024 * 1024):
            pass
    cached = cached_file_pages(snapshot)
    expected = 0 if cache == 'cold' else file_pages
    if cached != expected:
        raise RuntimeError(f'{cache} cache preparation left {cached}/{file_pages} pages, expected {expected}')
    return cached


@dataclass(frozen=True)
class Sample:
    ready_ms: float
    cached_before: int
    cached_after: int
    heap_present: int
    file_mapped: bool


def measure(command, env, snapshot, cached_before, heap_pages, hot_pages, original_pid):
    start = time.monotonic_ns()
    with subprocess.Popen(command, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as worker:
        try:
            if not select.select([worker.stdout], [], [], 30)[0]:
                raise TimeoutError(f'no READY output from {command}')
            line = worker.stdout.readline()
            ready_ms = (time.monotonic_ns() - start) / 1_000_000
            if not line:
                _, err = worker.communicate(timeout=5)
                raise RuntimeError(f'restore exited {worker.returncode} before READY: {err.decode()}')
            match = re.fullmatch(rb'ready pid=(\d+) heap=(0x[0-9a-f]+) pages=(\d+) hot=(\d+) sum=([0-9a-f]+)\n', line)
            assert match and int(match[1]) == worker.pid and worker.pid != original_pid, line
            assert (int(match[3]), int(match[4])) == (heap_pages, hot_pages), line
            cached_after = cached_file_pages(snapshot)
            resident = present_heap_pages(worker.pid, int(match[2], 16), heap_pages)
            maps = Path(f'/proc/{worker.pid}/maps').read_text()
            file_mapped = f' {snapshot.name}\n' in maps
            out, err = worker.communicate(b'x', timeout=15)
            assert worker.returncode == 0 and out == b'ok\n' and not err, (worker.returncode, out, err)
            return Sample(ready_ms, cached_before, cached_after, resident, file_mapped)
        except BaseException:
            worker.kill()
            worker.communicate()
            raise


def benchmark(template, directory, heap_mib, hot, trials, caches):
    if os.statvfs(directory).f_flag & os.ST_NOEXEC:
        raise RuntimeError('benchmark requires an executable snapshot mount')
    fixture = directory / 'checkpoint-heap'
    build_fixture('checkpoint_heap.c', fixture)
    env = dict(os.environ, VMIA_HOME=str(directory / 'state'))
    vmia = bundle_fixture(template, fixture, directory, env)
    path = directory / 'heap.snapshot'
    pid, out, err = run([vmia, 'checkpoint', path, '--', '/bin/probe', str(heap_mib), str(hot)], env=env)
    assert not out and not err, (out, err)

    pages = heap_mib * 1024 * 1024 // PAGE
    size = path.stat().st_size
    file_pages = (size + PAGE - 1) // PAGE
    host = os.uname()
    print(f'{host.machine} {host.release}, {PAGE}-byte pages, {trials} trials per mode/cache')
    print(f'heap={heap_mib} MiB ({pages} pages), working set={hot} heap pages, snapshot={file_pages} pages')
    report = {
        'schema_version': 1,
        'benchmark': 'heap_checkpoint',
        'architecture': host.machine,
        'kernel_release': host.release,
        'page_size_bytes': PAGE,
        'snapshot_size_bytes': size,
        'snapshot_file_pages': file_pages,
        'heap_mib': heap_mib,
        'heap_pages': pages,
        'working_set_heap_pages': hot,
        'trials_per_mode_cache': trials,
        'timing_method': 'monotonic time from before worker launch to receipt of the verified READY marker',
        'file_residency_method': 'mincore on the snapshot file before launch and after READY',
        'samples': [],
    }
    with path.open('rb') as snapshot:
        for cache in caches:
            samples = {'lazy': [], 'eager': []}
            for trial in range(trials):
                modes = ('lazy', 'eager') if trial % 2 == 0 else ('eager', 'lazy')
                for mode in modes:
                    cached = prepare_cache(snapshot, cache, file_pages)
                    options = ['--eager'] if mode == 'eager' else []
                    sample = measure([vmia, 'restore', *options, path], env, snapshot, cached, pages, hot, pid)
                    if mode == 'lazy':
                        assert sample.file_mapped and hot <= sample.heap_present <= pages, sample
                    else:
                        assert not sample.file_mapped and sample.heap_present == pages, sample
                    samples[mode].append(sample)
                    report['samples'].append({
                        'cache': cache,
                        'mode': mode,
                        'trial': trial + 1,
                        'start_to_ready_ms': sample.ready_ms,
                        'snapshot_resident_file_pages_before': sample.cached_before,
                        'snapshot_resident_file_pages_after': sample.cached_after,
                        'guest_heap_pages_present_after': sample.heap_present,
                        'snapshot_file_mapped': sample.file_mapped,
                    })
                    print(f'{cache:4} {mode:5} {trial + 1:2}  ready={sample.ready_ms:8.2f} ms  '
                          f'file_cache={sample.cached_before:6}->{sample.cached_after:<6}  heap_present={sample.heap_present}',
                          flush=True)
            for mode, values in samples.items():
                times = [sample.ready_ms for sample in values]
                added = [sample.cached_after - sample.cached_before for sample in values]
                heap = [sample.heap_present for sample in values]
                print(f'{cache:4} {mode:5} median={median(times):.2f} ms [{min(times):.2f}, {max(times):.2f}], '
                      f'added snapshot cache pages={median(added):g}, present heap pages={median(heap):g}')
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('--heap-mib', type=int, default=1024)
    parser.add_argument('--hot-pages', type=int, default=64)
    parser.add_argument('--trials', type=int, default=7)
    parser.add_argument('--cache', choices=('cold', 'warm', 'both'), default='both')
    parser.add_argument('--json', type=Path, help='write per-trial timings, file residency and heap presence to this path')
    args = parser.parse_args()
    if not (0 < args.heap_mib <= 1900 and args.trials > 0 and
            0 < args.hot_pages < args.heap_mib * 1024 * 1024 // PAGE // 2):
        parser.error('require a 1–1900 MiB heap, a positive trial count, and hot pages below half the heap')
    caches = ('cold', 'warm') if args.cache == 'both' else (args.cache,)
    with tempfile.TemporaryDirectory(prefix='vmia-checkpoint-bench-') as root:
        report = benchmark(args.template.resolve(), Path(root), args.heap_mib, args.hot_pages, args.trials, caches)
    if args.json is not None:
        args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
