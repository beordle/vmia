#!/usr/bin/env python3
"""Run the unmodified Linux ARM64 Bun and check JSC compilation and RWX invalidations."""

import argparse
from contextlib import contextmanager, nullcontext
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import select
import shutil
import statistics
import subprocess
import tempfile
import time

from suite import clean_environment, clean_instances, expect, require, run, runtime_launcher, start_instance


FIXTURES = Path(__file__).resolve().parent / 'fixtures'
BUN_SHA256 = '9bffe9599b2e3bde9fdbc3333e4c902833a97b8df077738e4f6b71c83e1c0475'
CHECKSUMS = {3735928559: 2887542939, 123456789: 3047973205, 2654435769: 2089444392}
CODE_STATS = re.compile(rb'^elfrun translated RWX writes=(\d+) invalidated_blocks=(\d+)$', re.M)
READY = b'BUN JSC READY'


@contextmanager
def macos_command(rootfs, worker, fixture):
    with tempfile.TemporaryDirectory(prefix='elfrun-bun-', dir='/private/tmp') as temporary:
        directory = Path(temporary)
        for name in (fixture, 'jsc_jit_workload.mjs'):
            shutil.copy2(FIXTURES / name, directory)
        control = directory / 'control.sock'
        supervisors = []
        try:
            start_instance(worker, rootfs, control, supervisors, home=directory)
            yield [worker, 'run', '--instance', control, '/usr/bin/bun'], f'/root/{fixture}'
        finally:
            clean_instances(supervisors)


def run_timed(command, environment, phases, timeout=180):
    started = time.monotonic()
    if not phases:
        result = run(command, environment=environment, timeout=timeout)
        return result, time.monotonic() - started, None

    deadline = started + timeout
    with tempfile.TemporaryFile() as stderr:
        with subprocess.Popen(command, env=environment, stdout=subprocess.PIPE, stderr=stderr,
                              bufsize=0) as process:
            output = bytearray()
            first_js = None
            try:
                while b'\n' not in output:
                    remaining = max(0, deadline - time.monotonic())
                    if not select.select([process.stdout], [], [], remaining)[0]:
                        raise subprocess.TimeoutExpired(command, timeout)
                    chunk = os.read(process.stdout.fileno(), 8192)
                    if not chunk:
                        break
                    output.extend(chunk)
                marker, separator, remainder = output.partition(b'\n')
                if separator and marker == READY:
                    first_js = time.monotonic() - started
                    output = remainder
                rest, _ = process.communicate(timeout=max(0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                process.kill()
                raise
            elapsed = time.monotonic() - started
            stderr.seek(0)
            result = subprocess.CompletedProcess(command, process.returncode, bytes(output) + rest, stderr.read())
            return result, elapsed, first_js


def hot_checksum(seed, rounds):
    value = seed
    for _ in range(rounds):
        value = ((value ^ 17) * 0x1f123bb5 + 2) & 0xffffffff
    return value


def check(command, fixture, translated, repeat, phases=False):
    environment = clean_environment(ELFRUN_SYSCALL_STATS='1') if translated else clean_environment()
    expect(run([*command, '--version'], environment=environment), 0, b'1.3.10\n')
    expected_hot = {seed: hot_checksum(seed, 262144) for seed in CHECKSUMS} if phases else {}
    samples = []
    for trial in range(1, repeat + 1):
        for seed, expected in CHECKSUMS.items():
            result, elapsed, first_js = run_timed([*command, fixture, str(seed)], environment, phases)
            expect(result, 0)
            record = json.loads(result.stdout)
            require(record['bun'] == '1.3.10' and record['seed'] == seed and record['checksum'] == expected
                    and 0 < record['optimized'] < 1_000_000 and record['wasm'] == 42,
                    f'unexpected JSC result: {record!r}')
            record.update(trial=trial, wall_seconds=round(elapsed, 6))
            if phases:
                require(first_js is not None, 'missing marker from first JS statement')
                require(record['rounds'] == 262144 and len(record['hot']) == 3 and
                        all(sample['checksum'] == expected_hot[seed] and sample['nanoseconds'] > 0
                            for sample in record['hot']), f'unexpected hot-loop result: {record!r}')
                require(0 < record['hotDfgBefore'] == record['hotDfgAfter'] < 1_000_000,
                        f'expected DFG to finish before the timed hot loop: {record!r}')
                require(all(value > 0 for value in record['phasesNs'].values()), 'invalid guest phase clock')
                record['first_js_seconds'] = round(first_js, 6)
            if translated:
                metrics = CODE_STATS.search(result.stderr)
                require(metrics is not None, f'missing RWX translation counters: {result.stderr[-1000:]!r}')
                writes, blocks = map(int, metrics.groups())
                require(writes > 0 and blocks > 0, f'JSC never rewrote translated code: {metrics.groups()!r}')
                record.update(rwx_write_checks=writes, invalidated_blocks=blocks)
            samples.append(record)
            print(json.dumps(record), flush=True)
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--rootfs', type=Path, help='Alpine aarch64 rootfs with /usr/bin/bun')
    source.add_argument('--bun', type=Path, help='Bun ELF to run directly on native ARM64 Linux')
    parser.add_argument('--unicorn', type=Path, help='AArch64 Unicorn built with the runtime patch')
    parser.add_argument('--worker', type=Path, help='reuse an existing macOS elfrun launcher')
    parser.add_argument('--repeat', type=int, default=2)
    parser.add_argument('--phases', action='store_true', help='measure launch, DFG warmup and steady JIT throughput')
    parser.add_argument('--json', required=True, type=Path)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error('--repeat must be positive')
    if args.rootfs and not (args.worker or args.unicorn):
        parser.error('--rootfs requires --unicorn or a compatible --worker')

    bun = args.bun.resolve() if args.bun else args.rootfs.resolve() / 'usr/bin/bun'
    with bun.open('rb') as binary:
        digest = hashlib.file_digest(binary, 'sha256').hexdigest()
    require(digest == BUN_SHA256, 'expected the official Bun 1.3.10 ARM64 musl ELF')
    fixture = 'bun_jsc_phases.js' if args.phases else 'bun_jsc_jit.js'
    if args.rootfs:
        require(platform.system() == 'Darwin' and platform.machine() == 'arm64', 'expected macOS arm64')
        runtime = Path(__file__).resolve().parents[3] / 'runtime/legacy'
        launcher = (nullcontext(args.worker.resolve()) if args.worker else
                    runtime_launcher(runtime, None, unicorn=args.unicorn.resolve()))
        with launcher as worker:
            with macos_command(args.rootfs.resolve(), worker, fixture) as (command, guest_fixture):
                samples = check(command, guest_fixture, True, args.repeat, args.phases)
    else:
        require(platform.system() == 'Linux' and platform.machine() == 'aarch64', 'expected native Linux ARM64')
        samples = check([bun], str(FIXTURES / fixture), False, args.repeat, args.phases)

    report = {'backend': 'macos-translated' if args.rootfs else 'linux-native', 'host': platform.platform(),
              'host_page_size': os.sysconf('SC_PAGE_SIZE'), 'bun_sha256': digest,
              'fixture_sha256': {name: hashlib.sha256((FIXTURES / name).read_bytes()).hexdigest()
                                 for name in (fixture, 'jsc_jit_workload.mjs')},
              'median_wall_seconds': statistics.median(row['wall_seconds'] for row in samples), 'samples': samples}
    if args.phases:
        report['median_first_js_seconds'] = statistics.median(row['first_js_seconds'] for row in samples)
        report['median_phases_ns'] = {key: statistics.median(row['phasesNs'][key] for row in samples)
                                      for key in samples[0]['phasesNs']}
        report['median_hot_ns_per_iteration'] = statistics.median(
            statistics.median(sample['nanoseconds'] for sample in row['hot']) / row['rounds'] for row in samples)
    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
