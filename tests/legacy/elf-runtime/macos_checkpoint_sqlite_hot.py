#!/usr/bin/env python3
"""Compare warm SQLite throughput after restoring one macOS session snapshot."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import select
import shutil
import signal
from statistics import median
import subprocess
import tempfile

from macos_session_checkpoint import descendants, gone, running, until


PAYLOAD_BYTES = 768


def sha256(path):
    with path.open('rb') as snapshot:
        return hashlib.file_digest(snapshot, 'sha256').hexdigest()


def save_database(elfrun, options, args):
    workload = [str(args.rows), str(args.points), str(args.scans)]
    with running([elfrun, 'checkpoint', '--session', *options, *workload],
                 stdout=subprocess.PIPE, stderr=subprocess.PIPE) as source:
        assert select.select([source.stdout], [], [], 120)[0], 'SQLite setup timed out'
        ready = source.stdout.readline().decode().split()
        if len(ready) != 2 or ready[0] != 'VMIA_SQLITE_READY':
            raise RuntimeError(('SQLite did not reach the savepoint', ready, source.stderr.read()))
        version = ready[1]
        old = until(lambda: descendants(source.pid), 'source SQLite worker did not start')
        assert len(old) == 1, old
        source.send_signal(signal.SIGUSR2)
        assert source.wait(timeout=120) == 0, source.stderr.read()
        assert all(gone(pid) for pid in old), old
        assert not source.stdout.read() and not source.stderr.read()
    return version


def trial(elfrun, options, mode, args):
    flags = ['--eager'] if mode == 'eager' else []
    with running([elfrun, 'restore', '--session', '--pager-stats', *flags, *options],
                 stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        output, error = process.communicate(b'G', timeout=180)
        assert process.returncode == 0 and not error, (mode, process.returncode, output, error)
    lines = output.decode().splitlines()
    assert len(lines) == 3, lines
    result = {}
    for name, line in zip(('point', 'scan'), lines[:2]):
        profile, count, ns, faults, pages, vm_faults, vm_pageins = line.split()
        count, ns, faults, pages, vm_faults, vm_pageins = map(int, (count, ns, faults, pages, vm_faults, vm_pageins))
        assert profile == name and count == (args.points if name == 'point' else args.scans) and ns > 0, line
        assert (faults, pages, vm_pageins) == (0, 0, 0), (mode, line)
        sample = dict(operations=count, elapsed_ns=ns, snapshot_faults=faults, snapshot_pages=pages,
                      vm_faults=vm_faults, vm_pageins=vm_pageins)
        if name == 'point':
            sample['qps'] = count * 1e9 / ns
        else:
            sample['rows_per_second'] = count * args.rows * 1e9 / ns
            sample['payload_mib_per_second'] = sample['rows_per_second'] * PAYLOAD_BYTES / 2**20
        result[profile] = sample
    tag, faults, pages = lines[2].split()
    faults, pages = int(faults), int(pages)
    assert tag == 'total', lines[2]
    if mode == 'portable':
        assert faults > 0 and pages > 0, lines[2]
    else:
        assert faults == pages == 0, lines[2]
    result.update(all_snapshot_faults=faults, all_snapshot_pages=pages)
    return result


def benchmark(elfrun, fixture, directory, args):
    root = directory / 'root'
    root.mkdir()
    shutil.copy2(fixture, root / 'sqlite-hot')
    snapshot = directory / 'sqlite.snapshot'
    options = ['--rootfs', root, snapshot, '--', '/sqlite-hot']
    version = save_database(elfrun, options, args)
    fingerprint = sha256(snapshot)
    size = snapshot.stat().st_size
    report = dict(sqlite_version=version, host=platform.platform(), arch=platform.machine(),
                  chip=subprocess.check_output(['sysctl', '-n', 'machdep.cpu.brand_string'], text=True).strip(),
                  rows=args.rows, payload_bytes_per_row=PAYLOAD_BYTES, snapshot_sha256=fingerprint,
                  snapshot_bytes=size, trials_per_mode=args.trials,
                  clock='guest CLOCK_MONOTONIC around verified prepared SQLite operations',
                  scan='NOT INDEXED aggregate, inspecting the first payload byte of every row', samples=[])
    print(f'SQLite {version}, {args.rows:,} rows, {size / 2**20:.2f} MiB, snapshot {fingerprint[:12]}', flush=True)
    for repetition in range(args.trials):
        modes = ('portable', 'eager') if repetition % 2 == 0 else ('eager', 'portable')
        for mode in modes:
            sample = trial(elfrun, options, mode, args)
            sample.update(mode=mode, trial=repetition + 1)
            report['samples'].append(sample)
            fault_counts = (sample['point']['vm_faults'], sample['scan']['vm_faults'])
            print(f'{mode:8} {repetition + 1:2}  point {sample["point"]["qps"]:9,.0f} QPS  '
                  f'scan {sample["scan"]["rows_per_second"] / 1e6:5.2f} Mrow/s  '
                  f'VM faults {fault_counts[0]}/{fault_counts[1]}  opened before exit {sample["all_snapshot_pages"]:,}',
                  flush=True)
    assert sha256(snapshot) == fingerprint, 'snapshot changed during the trials'
    summary = report['summary'] = {}
    for profile, metric in (('point', 'qps'), ('scan', 'rows_per_second')):
        metrics = {mode: [s[profile][metric] for s in report['samples'] if s['mode'] == mode]
                   for mode in ('portable', 'eager')}
        paired = [(portable / eager - 1) * 100 for portable, eager in zip(metrics['portable'], metrics['eager'])]
        summary[metric] = {mode: dict(median=median(values), minimum=min(values), maximum=max(values))
                           for mode, values in metrics.items()}
        summary[metric]['portable_vs_eager_paired_percent'] = dict(median=median(paired), minimum=min(paired),
                                                                  maximum=max(paired))
        print(f'{metric}: portable median={median(metrics["portable"]):,.1f} '
              f'eager median={median(metrics["eager"]):,.1f} paired delta={median(paired):+.2f}%', flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elfrun', type=Path)
    parser.add_argument('fixture', type=Path, help='fixed-address ARM64 Linux build of checkpoint_sqlite_hot.c')
    parser.add_argument('--rows', type=int, default=250000)
    parser.add_argument('--points', type=int, default=250000, help='lookups per sample')
    parser.add_argument('--scans', type=int, default=12, help='complete scans per sample')
    parser.add_argument('--trials', type=int, default=7, help='pairs of portable and eager restores')
    parser.add_argument('--work-dir', type=Path, help='keep the single snapshot and its matching ELF')
    parser.add_argument('--json', type=Path, help='save raw samples and summary')
    args = parser.parse_args()
    if min(args.rows, args.points, args.scans, args.trials) < 1:
        parser.error('row, query and trial counts must be positive')
    elfrun, fixture = args.elfrun.resolve(), args.fixture.resolve()
    if args.work_dir:
        args.work_dir.mkdir(parents=True, exist_ok=True)
        report = benchmark(elfrun, fixture, args.work_dir.resolve(), args)
    else:
        with tempfile.TemporaryDirectory(prefix='vmia-mac-sqlite-hot-') as directory:
            report = benchmark(elfrun, fixture, Path(directory), args)
    if args.json:
        args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
