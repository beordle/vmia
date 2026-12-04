#!/usr/bin/env python3
"""Measure VMIA restore to the first verified SQL response from SQLite's CLI."""

import argparse
from contextlib import nullcontext
import json
import os
from pathlib import Path
import select
import signal
import struct
from statistics import median
import subprocess
import tempfile
import time

from linux_checkpoint import bundle_fixture, run
from linux_checkpoint_bench import PAGE, cached_file_pages, prepare_cache
from linux_session_checkpoint import DIRECTORY, WORKER, child_pids, live_session, restore_command, wait_until
from linux_session_s3 import s3_snapshot


PAYLOAD = 768
S3_STATS = struct.Struct('<7Q')


def build_sqlite(source, output, session=False):
    repo = Path(__file__).resolve().parents[3]
    options = ['-DVMIA_SQLITE_SESSION'] if session else []
    subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-static-pie', '-DSQLITE_THREADSAFE=0', *options,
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


def save_session(vmia, env, path, rows):
    command = [vmia, 'checkpoint', '--session', path, '--', '/bin/probe', '-batch', '-noinit',
               '-list', '-cmd', setup_sql(rows), ':memory:']
    with live_session(command, env) as source:
        if not select.select([source.stdout], [], [], 60)[0] or source.stdout.readline() != b'VMIA_SQLITE_READY\n':
            os.set_blocking(source.stderr.fileno(), False)
            raise RuntimeError(f'SQLite did not reach the session savepoint: {source.stderr.read()}')
        pid, = wait_until(lambda: child_pids(source.pid), 'missing source SQLite worker')
        os.kill(source.pid, signal.SIGUSR2)
        source.wait(timeout=60)
        output, error = source.communicate()
        assert source.returncode == 0 and not output and not error, (source.returncode, output, error)
        assert not Path(f'/proc/{pid}').exists(), pid
    with path.open('rb') as snapshot:
        magic, version, _, _, workers, *_ = DIRECTORY.unpack(snapshot.read(DIRECTORY.size))
        _, _, guest_pid, _, threads, _ = WORKER.unpack(snapshot.read(WORKER.size))
        assert (magic, version, workers, guest_pid, threads) == (b'VMIASES1', 4, 1, pid, 1)
    return pid


def session_response(vmia, env, target, snapshot, mode, original_pid, request, expected, key):
    stats_file = tempfile.TemporaryFile() if mode == 's3' else nullcontext(None)
    with stats_file as stats:
        pass_fds = ()
        if stats is not None:
            stats.truncate(S3_STATS.size)
            pass_fds = (stats.fileno(),)
            env = dict(env, VMIA_S3_STATS_FD=str(stats.fileno()))
        start = time.monotonic_ns()
        with live_session(restore_command(vmia, target, mode), env, pass_fds) as worker:
            payload = b'G' + request
            assert worker.stdin.write(payload) == len(payload)
            if not select.select([worker.stdout], [], [], 300)[0]:
                raise TimeoutError(f'no SQL reply in {mode} mode')
            answer = worker.stdout.readline()
            elapsed_ms = (time.monotonic_ns() - start) / 1_000_000
            if answer != expected:
                os.set_blocking(worker.stderr.fileno(), False)
                raise AssertionError((answer, expected, worker.stderr.read()))
            sample = {'first_reply_ms': elapsed_ms}
            if stats is not None:
                (meta_requests, meta_bytes, page_requests, page_bytes, submitted, received, peak) = (
                    S3_STATS.unpack(os.pread(stats.fileno(), S3_STATS.size, 0)))
                size = os.fstat(snapshot.fileno()).st_size
                assert meta_requests > 0 and page_requests > 0 and page_bytes >= page_requests * PAGE
                assert page_bytes % PAGE == 0
                assert 0 < meta_bytes < size, meta_bytes
                sample.update(range_requests=meta_requests + page_requests, range_bytes=meta_bytes + page_bytes,
                              metadata_requests=meta_requests, metadata_bytes=meta_bytes,
                              page_requests=page_requests, page_bytes=page_bytes, pages_transferred=page_bytes // PAGE)
                if submitted:
                    assert submitted >= page_requests and received >= page_bytes and 0 < peak <= 4
                    sample.update(range_requests_submitted=meta_requests + submitted, range_body_bytes_received=meta_bytes + received,
                                  worker_peak_page_ranges=peak)
            else:
                sample['snapshot_cache_pages'] = cached_file_pages(snapshot)
            pid, = child_pids(worker.pid)
            assert pid != original_pid
            status = dict(line.split(':', 1) for line in Path(f'/proc/{pid}/status').read_text().splitlines())
            sample.update(worker_peak_rss_kib=int(status['VmHWM'].split()[0]),
                          worker_rss_at_reply_kib=int(status['VmRSS'].split()[0]))
            maps = Path(f'/proc/{pid}/maps').read_text()
            assert (f' {snapshot.name}\n' in maps) == (mode == 'lazy')
            sql = (f'UPDATE events SET tenant=999 WHERE id={key};\n'
                   f'SELECT tenant FROM events WHERE id={key};\nSELECT vmia_benchmark_exit();\n')
            output, error = worker.communicate(sql.encode(), timeout=15)
            assert worker.returncode == 0 and output == b'999\n' and not error, (worker.returncode, output, error)
            return sample


def benchmark_session(template, source, directory, args):
    if os.statvfs(directory).f_flag & os.ST_NOEXEC:
        raise RuntimeError('benchmark requires an executable snapshot mount')
    sqlite = directory / 'sqlite3'
    version = build_sqlite(source, sqlite, session=True)
    env = dict(os.environ, VMIA_HOME=str(directory / 'state'))
    vmia = bundle_fixture(template, sqlite, directory, env)
    path = directory / 'sqlite.snapshot'
    pid = save_session(vmia, env, path, args.rows)
    size = path.stat().st_size
    host = os.uname()
    profiles = ('lookup', 'scan') if args.query == 'both' else (args.query,)
    key = max(1, args.rows // 2)
    report = {
        'benchmark': 'sqlite_session_checkpoint', 'sqlite_version': version, 'architecture': host.machine,
        'kernel_release': host.release, 'page_size_bytes': PAGE, 'snapshot_size_bytes': size,
        'rows': args.rows, 'payload_bytes_per_row': PAYLOAD, 'lookup_key': key,
        'guest_processes': 1, 'guest_threads': 1, 'trials_per_query_mode': args.trials,
        'clock': 'before restore launch to receipt of the first verified SQL result row',
        'cache': 'local Linux file cache emptied each round; fresh S3 client, MinIO server cache left as-is',
        'range_accounting': 'completed HTTP 206 ranges and their bytes; live fields include outstanding ranges and body bytes received',
        'memory_accounting': 'Linux worker VmHWM and VmRSS sampled after the first reply',
        'samples': [],
    }
    print(f'SQLite {version} on {host.machine} {host.release}, {args.rows} rows, '
          f'{size / 1024**2:.2f} MiB session snapshot, {args.trials} trials per query and mode', flush=True)
    with path.open('rb') as snapshot, s3_snapshot(path, args.session_s3_bucket, env) as uri:
        for profile in profiles:
            request, expected = workload(profile, args.rows, key)
            results = {'lazy': [], 's3': []}
            for trial in range(args.trials):
                modes = ('lazy', 's3') if trial % 2 == 0 else ('s3', 'lazy')
                for mode in modes:
                    if mode == 'lazy':
                        prepare_cache(snapshot, 'cold', (size + PAGE - 1) // PAGE)
                    sample = session_response(vmia, env, uri if mode == 's3' else path, snapshot,
                                              mode, pid, request, expected, key)
                    sample.update(profile=profile, mode=mode, trial=trial + 1)
                    report['samples'].append(sample)
                    results[mode].append(sample)
                    traffic = (f'{sample["range_requests"]} ranges, {sample["range_bytes"]} bytes '
                               f'({sample["page_requests"]} private-page ranges, {sample["pages_transferred"]} pages)'
                               if mode == 's3' else
                               f'{sample["snapshot_cache_pages"]} local cache pages')
                    print(f'{profile:6} {mode:4} {trial + 1:2} {sample["first_reply_ms"]:9.2f} ms  {traffic}  '
                          f'worker peak={sample["worker_peak_rss_kib"]} KiB', flush=True)
            for mode, samples in results.items():
                times = [sample['first_reply_ms'] for sample in samples]
                print(f'{profile:6} {mode:4} median={median(times):.2f} ms [{min(times):.2f}, {max(times):.2f}], '
                      f'under 1 s={sum(t < 1000 for t in times)}/{len(times)}', flush=True)
    return report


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
    caches = ('cold', 'warm') if args.cache in (None, 'both') else (args.cache,)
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
    parser.add_argument('--cache', choices=('cold', 'warm', 'both'), help='session/S3 comparison uses cold clients')
    parser.add_argument('--session-s3-bucket', help='compare cold local session restore with this existing S3 bucket')
    parser.add_argument('--json', type=Path, help='write per-trial timings and snapshot file residency to this path')
    args = parser.parse_args()
    if args.rows <= 0 or args.trials <= 0:
        parser.error('rows and trials must be positive')
    if args.session_s3_bucket and args.cache not in (None, 'cold'):
        parser.error('--session-s3-bucket uses cold clients')
    if args.session_s3_bucket and not all(os.getenv(key) for key in
                                           ('VMIA_S3_ENDPOINT', 'AWS_ACCESS_KEY_ID', 'AWS_SECRET_ACCESS_KEY')):
        parser.error('--session-s3-bucket requires VMIA_S3_ENDPOINT and AWS credentials')
    with tempfile.TemporaryDirectory(prefix='vmia-checkpoint-sqlite-') as root:
        measure = benchmark_session if args.session_s3_bucket else benchmark
        report = measure(args.template.resolve(), args.amalgamation.resolve(), Path(root), args)
    if args.json is not None:
        args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
