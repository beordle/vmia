#!/usr/bin/env python3
"""Measure VMIA restore to the first verified SQL response from SQLite's CLI."""

import argparse
import json
import os
from pathlib import Path
import select
from statistics import median
import subprocess
import tempfile
import time

from linux_checkpoint import bundle_fixture, run
from linux_checkpoint_bench import PAGE, cached_file_pages, prepare_cache


PAYLOAD = 768


def build_sqlite(source, output):
    repo = Path(__file__).resolve().parents[3]
    subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-static-pie', '-DSQLITE_THREADSAFE=0',
                    '-DSQLITE_SHELL_INIT_PROC=vmia_sqlite_init', '-I', source, '-I', repo / 'runtime/legacy/linux',
                    source / 'shell.c', source / 'sqlite3.c',
                    repo / 'tests/legacy/elf-runtime/fixtures/checkpoint_sqlite.c', '-ldl', '-lm', '-pthread',
                    '-o', output], check=True)
    return subprocess.check_output([output, '-version'], text=True).split()[0]


def setup_sql(rows):
    return f'''
        PRAGMA page_size=4096;
        PRAGMA temp_store=MEMORY;
        BEGIN;
        CREATE TABLE events(id INTEGER PRIMARY KEY, tenant INTEGER NOT NULL, payload BLOB NOT NULL);
        WITH RECURSIVE seq(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM seq WHERE n < {rows})
        INSERT INTO events SELECT n, n%97, randomblob({PAYLOAD}) FROM seq;
        CREATE INDEX events_by_tenant ON events(tenant, id);
        COMMIT;
        CREATE TEMP TABLE resume_marker(value INTEGER NOT NULL);
        INSERT INTO resume_marker SELECT vmia_savepoint();
    '''


def workload(profile, rows, key):
    marker = '(SELECT value FROM resume_marker)'
    if profile == 'lookup':
        sql = f'SELECT id,tenant,length(payload),{marker} FROM events WHERE id={key};'
        answer = f'{key}|{key % 97}|{PAYLOAD}|0'
    else:
        sql = f'SELECT count(*),sum(id),sum(length(payload)),{marker} FROM events;'
        answer = f'{rows}|{rows * (rows + 1) // 2}|{rows * PAYLOAD}|0'
    return (sql + '\n').encode(), (answer + '\n').encode()


def first_response(vmia, env, snapshot, eager, original_pid, request, expected, key):
    options = ['--eager'] if eager else []
    command = [vmia, 'restore', *options, snapshot.name]
    start = time.monotonic_ns()
    with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as worker:
        try:
            assert worker.pid != original_pid
            assert os.write(worker.stdin.fileno(), request) == len(request)
            if not select.select([worker.stdout], [], [], 30)[0]:
                raise TimeoutError(f'no SQL response from {command}')
            answer = worker.stdout.readline()
            elapsed_ms = (time.monotonic_ns() - start) / 1_000_000
            if not answer:
                _, error = worker.communicate(timeout=5)
                raise RuntimeError(f'restore exited {worker.returncode} before SQL output: {error.decode()}')
            assert answer == expected, (answer, expected)
            cached = cached_file_pages(snapshot)
            maps = Path(f'/proc/{worker.pid}/maps').read_text()
            assert (f' {snapshot.name}\n' in maps) != eager, maps

            # Verify a subsequent write in the same CLI session. Every trial
            # starts from the original snapshot and expects the old value.
            sql = f'UPDATE events SET tenant=999 WHERE id={key};\nSELECT tenant FROM events WHERE id={key};\n.quit\n'
            output, error = worker.communicate(sql.encode(), timeout=10)
            assert worker.returncode == 0 and output == b'999\n' and not error, (worker.returncode, output, error)
            return elapsed_ms, cached
        except BaseException:
            worker.kill()
            worker.communicate()
            raise


def benchmark(template, source, directory, args):
    if os.statvfs(directory).f_flag & os.ST_NOEXEC:
        raise RuntimeError('benchmark requires an executable snapshot mount')
    sqlite = directory / 'sqlite3'
    version = build_sqlite(source, sqlite)
    env = dict(os.environ, VMIA_HOME=str(directory / 'state'))
    vmia = bundle_fixture(template, sqlite, directory, env)
    path = directory / 'sqlite.snapshot'
    pid, out, err = run([vmia, 'checkpoint', path, '--', '/bin/probe', '-batch', '-noinit',
                         '-list', '-cmd', setup_sql(args.rows), ':memory:'], env=env)
    assert not out and not err, (out, err)

    size = path.stat().st_size
    file_pages = (size + PAGE - 1) // PAGE
    host = os.uname()
    print(f'SQLite {version} on {host.machine} {host.release}, {PAGE}-byte pages')
    print(f'rows={args.rows}, snapshot={size / (1024 * 1024):.2f} MiB ({file_pages} pages), '
          f'{args.trials} trials per mode/cache/query', flush=True)
    profiles = ('lookup', 'scan') if args.query == 'both' else (args.query,)
    caches = ('cold', 'warm') if args.cache == 'both' else (args.cache,)
    key = max(1, args.rows // 2)
    report = {
        'schema_version': 1,
        'benchmark': 'sqlite_checkpoint',
        'sqlite_version': version,
        'architecture': host.machine,
        'kernel_release': host.release,
        'page_size_bytes': PAGE,
        'snapshot_size_bytes': size,
        'snapshot_file_pages': file_pages,
        'rows': args.rows,
        'payload_bytes_per_row': PAYLOAD,
        'lookup_key': key,
        'trials_per_mode_cache_profile': args.trials,
        'timing_method': 'monotonic time from before worker launch to receipt of the first verified SQL response',
        'file_residency_method': 'mincore on the snapshot file before launch and after the response',
        'samples': [],
    }
    with path.open('rb') as snapshot:
        for profile in profiles:
            request, expected = workload(profile, args.rows, key)
            for cache in caches:
                samples = {'lazy': [], 'eager': []}
                for trial in range(args.trials):
                    modes = ('lazy', 'eager') if trial % 2 == 0 else ('eager', 'lazy')
                    for mode in modes:
                        before = prepare_cache(snapshot, cache, file_pages)
                        elapsed, after = first_response(vmia, env, snapshot, mode == 'eager', pid, request, expected, key)
                        samples[mode].append((elapsed, after - before))
                        report['samples'].append({
                            'profile': profile,
                            'cache': cache,
                            'mode': mode,
                            'trial': trial + 1,
                            'start_to_first_verified_response_ms': elapsed,
                            'snapshot_resident_file_pages_before': before,
                            'snapshot_resident_file_pages_after': after,
                        })
                        print(f'{profile:6} {cache:4} {mode:5} {trial + 1:2} {elapsed:8.2f} ms '
                              f'file_cache={before:6}->{after}', flush=True)
                for mode, values in samples.items():
                    times, pages = zip(*values)
                    print(f'{profile:6} {cache:4} {mode:5} median={median(times):.2f} ms '
                          f'[{min(times):.2f}, {max(times):.2f}], added snapshot cache pages={median(pages):g}',
                          flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('amalgamation', type=Path, help='SQLite source directory containing shell.c and sqlite3.c')
    parser.add_argument('--rows', type=int, default=250_000)
    parser.add_argument('--trials', type=int, default=7)
    parser.add_argument('--query', choices=('lookup', 'scan', 'both'), default='both')
    parser.add_argument('--cache', choices=('cold', 'warm', 'both'), default='both')
    parser.add_argument('--json', type=Path, help='write per-trial timings and snapshot file residency to this path')
    args = parser.parse_args()
    if args.rows <= 0 or args.trials <= 0:
        parser.error('rows and trials must be positive')
    with tempfile.TemporaryDirectory(prefix='vmia-checkpoint-sqlite-') as root:
        report = benchmark(args.template.resolve(), args.amalgamation.resolve(), Path(root), args)
    if args.json is not None:
        args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
