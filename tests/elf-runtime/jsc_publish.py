#!/usr/bin/env python3
"""Compare real JavaScriptCore with and without its page writer protocol."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import time


FIXTURE = Path(__file__).resolve().parent / 'fixtures' / 'jsc_jit_shell.mjs'
SEEDS = (3735928559, 123456789, 2654435769)
COMPILATION = ('serial', 'concurrent')
PROTECTION = re.compile(r'mprotect\(0x[0-9a-f]+, \d+, (PROT_READ\|(?:PROT_WRITE\|)?PROT_EXEC)\)\s+= 0')


def run(binary, seed, mode, compilation, trace):
    environment = dict(os.environ, ELFRUN_JSC_SEAL_PAGES='1' if mode == 'rx' else '0')
    concurrent = 'true' if compilation == 'concurrent' else 'false'
    command = [binary, f'--useConcurrentJIT={concurrent}', f'--module-file={FIXTURE}', '--', str(seed)]
    started = time.monotonic()
    result = subprocess.run([*trace, *command], env=environment, capture_output=True, text=True, timeout=120)
    elapsed = time.monotonic() - started
    if result.returncode:
        raise RuntimeError(f'{mode} {compilation} seed={seed} exit={result.returncode}\n{result.stderr[-2000:]}')
    record = json.loads(result.stdout)
    if record['seed'] != seed or record['wasm'] != 42 or not 0 < record['optimized'] < 1_000_000:
        raise RuntimeError(f'{mode} did not produce the expected JSC result: {record!r}')
    record['elapsed_seconds'] = round(elapsed, 6)
    return record


def protection_counts(prefix):
    events = [access for trace in sorted(prefix.parent.glob(f'{prefix.name}.*'))
              for access in PROTECTION.findall(trace.read_text())]
    return {'rx': events.count('PROT_READ|PROT_EXEC'), 'rwx': events.count('PROT_READ|PROT_WRITE|PROT_EXEC')}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--jsc', required=True, type=lambda value: Path(value).resolve())
    parser.add_argument('--strace', default='strace')
    parser.add_argument('--json', required=True, type=Path)
    parser.add_argument('--repeat', type=int, default=3)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error('--repeat must be positive')

    samples = []
    for compilation in COMPILATION:
        for i in range(args.repeat * len(SEEDS)):
            seed = SEEDS[i % len(SEEDS)]
            order = ('rwx', 'rx') if i % 2 == 0 else ('rx', 'rwx')
            pair = {mode: run(args.jsc, seed, mode, compilation, ()) for mode in order}
            if pair['rwx']['checksum'] != pair['rx']['checksum']:
                raise RuntimeError(f'publication changed the workload result for {compilation} seed {seed}')
            samples.append({'compilation': compilation, 'trial': i // len(SEEDS) + 1, **pair})

    transitions = {}
    args.json.parent.mkdir(parents=True, exist_ok=True)
    directory = tempfile.mkdtemp(prefix=args.json.stem + "-traces-", dir=args.json.parent)
    for compilation in COMPILATION:
        pair = {}
        for mode in ('rwx', 'rx'):
            prefix = Path(directory) / f'{compilation}-{mode}'
            run(args.jsc, SEEDS[0], mode, compilation,
                [args.strace, '-ff', '-q', '-e', 'trace=mprotect', '-o', prefix])
            pair[mode] = protection_counts(prefix)
        if any(pair['rx'][access] <= pair['rwx'][access] for access in ('rx', 'rwx')):
            raise RuntimeError(f'expected additional JIT open and seal transitions for {compilation}: {pair!r}')
        transitions[compilation] = pair
    timing = {}
    for compilation in COMPILATION:
        medians = {mode: statistics.median(sample[mode]['elapsed_seconds'] for sample in samples
                                          if sample['compilation'] == compilation) for mode in ('rwx', 'rx')}
        timing[compilation] = {'median_seconds': medians, 'rx_over_rwx': medians['rx'] / medians['rwx']}
    fixture_hashes = {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
                      for path in (FIXTURE, FIXTURE.with_name('jsc_jit_workload.mjs'))}
    report = {'host': platform.platform(), 'machine': platform.machine(),
              'host_page_size': os.sysconf('SC_PAGESIZE'), 'repeat': args.repeat,
              'fixture_sha256': fixture_hashes, 'timing': timing, 'trace_directory': str(directory),
              'jsc_sha256': hashlib.sha256(args.jsc.read_bytes()).hexdigest(), 'samples': samples,
              'mprotect_transitions': transitions}
    args.json.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report))


if __name__ == '__main__':
    main()
