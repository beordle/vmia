#!/usr/bin/env python3
"""Compare local lazy paging with a cold VMIA client against a local S3 server."""

import argparse
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import selectors
from statistics import median
import subprocess
import struct
import tempfile
from threading import Thread
import time
from uuid import uuid4

from linux_session_checkpoint import (
    DIRECTORY, HEAPS, PAGE, WORKER, check_restore, checkpoint, first_response, live_session, prepare_cache,
    prepare_fixture, restore_command, run,
)


def transfer(operation, uri, env, file=None):
    endpoint = env['VMIA_S3_ENDPOINT'].rstrip('/')
    region = env.get('AWS_REGION') or env.get('AWS_DEFAULT_REGION') or 'us-east-1'

    def escape(value):
        assert not any(character in value for character in '\r\n\0')
        return value.replace('\\', '\\\\').replace('"', '\\"')

    credentials = escape(f"{env['AWS_ACCESS_KEY_ID']}:{env['AWS_SECRET_ACCESS_KEY']}")
    config = f'user = "{credentials}"\n'
    if token := env.get('AWS_SESSION_TOKEN'):
        config += f'header = "x-amz-security-token: {escape(token)}"\n'
    command = ['curl', '--config', '-', '--noproxy', '*', '--fail', '--silent', '--show-error',
               '--max-time', '120', '--aws-sigv4', f'aws:amz:{region}:s3', '--request', operation,
               '--header', 'x-amz-content-sha256: UNSIGNED-PAYLOAD', f'{endpoint}/{uri[5:]}']
    if file:
        command.extend(['--upload-file', str(file)])
    subprocess.run(command, input=config.encode(), stdout=subprocess.DEVNULL, env=env, check=True, timeout=125)


@contextmanager
def s3_snapshot(path, bucket, env):
    uri = f's3://{bucket}/vmia-checkpoint-test/{uuid4().hex}'
    transfer('PUT', uri, env, path)
    try:
        yield uri
    finally:
        transfer('DELETE', uri, env)


def check_waits(vmia, directory, env, bucket):
    for mode in ('checkpoint', 'timeout'):
        snapshot = directory / mode
        source = checkpoint(vmia, snapshot, env, mode)
        with s3_snapshot(snapshot, bucket, env) as uri:
            if mode == 'timeout':
                time.sleep(3.1)
            check_restore(vmia, uri, env, source.threads, 's3')
    output, error = run([vmia, 'restore', '--session', '--eager', uri], env, code=2)
    assert not output and b'on-demand' in error, (output, error)
    output, error = run([vmia, 'restore', '--session', uri], env, code=2)
    assert not output and b'--pager=userfaultfd' in error, (output, error)
    damaged = directory / 'damaged'
    data = bytearray((directory / 'checkpoint').read_bytes())
    offset, *_ = WORKER.unpack_from(data, DIRECTORY.size + WORKER.size)
    struct.pack_into('<Q', data, offset, 0)
    damaged.write_bytes(data)
    with s3_snapshot(damaged, bucket, env) as uri:
        output, error = run(restore_command(vmia, uri, 's3'), dict(env, ELFRUN_TRACE='all'), code=125)
        assert not output and b'[trace:' not in error and b'before guest entry' in error, (output, error)
    print('S3 checkpoint: pipe messages consumed once; futex wakes and expired deadlines survived', flush=True)


def check_ignored_range(vmia, env):
    requests = []
    class IgnoresRange(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_HEAD(self):
            self.send_response(200)
            self.send_header('Content-Length', '1048576')
            self.send_header('ETag', '"pinned"')
            self.end_headers()

        def do_GET(self):
            requests.append((self.headers.get('Range'), self.headers.get('If-Match')))
            self.do_HEAD()
            self.wfile.write(b'x')

    with HTTPServer(('127.0.0.1', 0), IgnoresRange) as server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            endpoint = f'http://127.0.0.1:{server.server_port}'
            command = restore_command(vmia, 's3://test/object', 's3')
            output, error = run(command, dict(env, VMIA_S3_ENDPOINT=endpoint, ELFRUN_TRACE='all'), code=125)
            assert not output and b'[trace:' not in error and b'Protocol error' in error, (output, error)
            assert len(requests) == 1 and requests[0][0].startswith('bytes=0-') and requests[0][1] == '"pinned"', requests
        finally:
            server.shutdown()
            thread.join()
    print('S3 checkpoint: a server returning HTTP 200 to a Range request is rejected before guest entry', flush=True)


def check_changed_object(vmia, directory, uri, env):
    replacement = directory / 'replacement'
    replacement.write_bytes(b'changed snapshot')
    with live_session(restore_command(vmia, uri, 's3'), env) as worker:
        worker.stdin.write(b'a')
        with selectors.DefaultSelector() as ready:
            ready.register(worker.stdout, selectors.EVENT_READ)
            assert ready.select(10), 'S3 worker did not reach its first reply'
        assert worker.stdout.readline().startswith(b'session reply a ')
        transfer('PUT', uri, env, replacement)
        output, error = worker.communicate(b'Z', timeout=10)
        assert worker.returncode == 125 and not output and b'S3 page restore' in error and b'Stale' in error, (
            worker.returncode, output, error)
    print('S3 checkpoint: changing the object fails the next missing-page Range and stops the worker group')


def compare(vmia, directory, env, args):
    check_waits(vmia, directory, env, args.bucket)
    check_ignored_range(vmia, env)
    snapshot = directory / 'session.snapshot'
    source = checkpoint(vmia, snapshot, env, 'benchmark', heap_args=(str(args.heap_mib), str(args.hot_pages)))
    match = HEAPS.search(source.output)
    assert match, source.output
    heaps = (int(match[1], 16), int(match[2], 16), int(match[3]), int(match[4]))
    size = snapshot.stat().st_size
    file_pages = (size + PAGE - 1) // PAGE
    host = os.uname()
    report = {
        'architecture': host.machine, 'kernel_release': host.release, 'page_size': PAGE,
        'private_heap_mib_per_process': args.heap_mib, 'hot_pages_per_process': args.hot_pages,
        'snapshot_size_bytes': size, 'trials_per_mode': args.trials,
        'cache': 'fresh Linux file cache for local restore; fresh S3 client, server cache left as-is',
        'clock': 'start of restore command to first verified stdout reply to a stdin request',
        'samples': [],
    }
    print(f'{host.machine} {host.release}  {args.trials} trials per mode  2 × {args.heap_mib} MiB heaps  '
          f'{args.hot_pages} hot pages each  object={size} bytes', flush=True)
    with snapshot.open('rb') as local, s3_snapshot(snapshot, args.bucket, env) as remote:
        for trial in range(args.trials):
            request = bytes([ord('a') + trial % 26])
            modes = ('lazy', 's3') if trial % 2 == 0 else ('s3', 'lazy')
            for mode in modes:
                row = {'mode': mode, 'trial': trial + 1}
                if mode == 'lazy':
                    prepare_cache(local, 'cold', file_pages)
                    elapsed, cached, present = first_response(vmia, snapshot, env, mode, local, source, heaps, request)
                    row.update(local_snapshot_pages=cached)
                    traffic = f'local snapshot pages={cached}'
                else:
                    with tempfile.TemporaryFile() as stats:
                        elapsed, counts, present = first_response(vmia, remote, env, mode, local,
                                                                   source, heaps, request, stats)
                    metadata_requests, metadata, page_requests, page_bytes = counts
                    pages, remainder = divmod(page_bytes, PAGE)
                    assert sum(present) <= pages and page_requests <= pages and not remainder, (counts, present)
                    assert metadata > 0 and metadata + page_bytes < size, counts
                    row.update(s3_metadata_requests=metadata_requests, s3_metadata_bytes=metadata,
                               s3_page_requests=page_requests, s3_pages=pages, s3_page_bytes=page_bytes,
                               s3_total_bytes=metadata + page_bytes)
                    traffic = f'S3 page_ranges={page_requests} pages={pages} page_bytes={page_bytes} metadata_bytes={metadata}'
                row.update(first_reply_ms=elapsed, heap_pages_present=sum(present))
                report['samples'].append(row)
                print(f'{mode:4} {trial + 1:2}  reply={elapsed:8.2f} ms  {traffic}  heap_present={sum(present)}', flush=True)
        check_changed_object(vmia, directory, remote, env)
    for mode in ('lazy', 's3'):
        samples = [row for row in report['samples'] if row['mode'] == mode]
        times = [row['first_reply_ms'] for row in samples]
        print(f'{mode:4} median={median(times):.2f} ms [{min(times):.2f}, {max(times):.2f}]', flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('bucket', help='existing bucket on VMIA_S3_ENDPOINT')
    parser.add_argument('--fixture', type=Path)
    parser.add_argument('--heap-mib', type=int, default=512)
    parser.add_argument('--hot-pages', type=int, default=32)
    parser.add_argument('--trials', type=int, default=7)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    if not all(os.getenv(k) for k in ('VMIA_S3_ENDPOINT', 'AWS_ACCESS_KEY_ID', 'AWS_SECRET_ACCESS_KEY')):
        parser.error('set VMIA_S3_ENDPOINT and AWS credentials')
    if not (1 <= args.heap_mib <= 1500 and args.trials > 0 and
            0 < args.hot_pages < args.heap_mib * 1024 * 1024 // PAGE // 2):
        parser.error('require a 1–1500 MiB heap per process, positive trials, and hot pages below half the heap')
    with tempfile.TemporaryDirectory(prefix='vmia-session-s3-') as folder:
        directory = Path(folder)
        fixture = args.fixture or directory / 'session-guest'
        if not args.fixture:
            source = Path(__file__).parent / 'fixtures/session_process_tree.c'
            subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-static-pie', '-pthread', '-Wall',
                            '-Wextra', '-Werror', source, '-o', fixture], check=True)
        vmia, env = prepare_fixture(args.template.resolve(), fixture.resolve(), directory)
        report = compare(vmia, directory, env, args)
        if args.json:
            args.json.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
