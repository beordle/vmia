#!/usr/bin/env python3
"""Stability sweep of the Linux x86-64 worker: the same guest programs run again and again, to find
crashes, hangs and wrong results that show up in a few percent of runs (runtime/refactor/stability.md).

    python3 tests/stress/stress.py build OUT
    python3 tests/stress/stress.py run OUT [--only GLOB...] [--condition idle,load,banks]
        [--count N] [--jobs J] [--minutes M] [--worker PATH] [--tag TAG]
    python3 tests/stress/stress.py report OUT [--tag TAG]
    python3 tests/stress/stress.py list

`build` builds the worker (runtime/tools/build_linux.sh) and the guest programs into OUT, and records
what the programs that check themselves by a printed value print natively (OUT/expected.json).
`run` runs each selected case COUNT times under each condition and appends one JSON line per run to
OUT/results-TAG.jsonl; a run that did not pass keeps its output in OUT/fail/. `report` prints the
table of passes and failures by case and condition.

Conditions:
  idle   nothing else runs (beyond the other jobs of this sweep, --jobs).
  load   one native busy loop per host CPU runs meanwhile, so the guest's threads are preempted at
         any point and wait for a CPU.
  banks  the engine's code space is a few small banks (--debug shadow-banks), so that it is retired
         and reused all the time.

A run fails as: `signal NAME` (the worker or the guest died of a signal), `hang` (no exit before
the case's timeout; OUT/fail/ keeps each thread's kernel stack and system call), `exit N` (another
status than the case's), or `wrong` (a line the case requires is missing). Needs an x86-64 Linux
host, zig (ZIG) for the static guest programs, and for some cases java/javac, jsc
(libjavascriptcoregtk-bin), node and go; a case whose program is missing is skipped.
"""

import argparse
import fnmatch
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
LINUX = ROOT / 'tests/linux'
PERF = ROOT / 'tests/perf'
ELF = ROOT / 'tests/elf-runtime'

# Bank limits of the `banks` condition: few banks for the small programs, which translate little,
# and more of a larger size for the large ones, which would otherwise spend the run translating.
SMALL_BANKS = '3:65536'
LARGE_BANKS = '4:1048576'


class Case:
    def __init__(self, name, argv, timeout, lines=(), status=0, env=None, large=False, needs=(), expected=None,
                 banks=None, debug=()):
        self.name = name
        self.argv = argv            # OUT-relative names start with '{out}/'
        self.timeout = timeout      # seconds, idle; the other conditions get more (Case.limit)
        self.lines = lines          # regular expressions, each must match a whole stdout line
        self.status = status
        self.env = env or {}    # the guest's, on top of the caller's
        self.banks = banks          # the case's own bank limit, under every condition
        self.debug = debug          # further debugging switches (vmia run --debug)
        self.large = large
        self.needs = needs          # host programs the case runs
        self.expected = expected    # key of OUT/expected.json: its value is a required line

    def limit(self, condition):
        return self.timeout * (3 if condition != 'idle' else 1)


def jit_case(name, count, extra=(), banks=None, timeout=120):
    return Case(f'linux.jit-{name}', ['{out}/jit', name, *extra], timeout, [f'ok {name} {count}'], banks=banks)


CASES = [
    # tests/linux: the smoke programs (fork, vfork, threads, signals, futexes, epoll ...), process
    # creation under load, vector state, and code that changes as it runs.
    Case('linux.smoke', ['{out}/smoke'], 120, ['PASSED'], env={'SMOKE_ENV': 'yes', 'SMOKE_TEST_HOOKS': '1'},
         debug=('test-hooks',)),
    Case('linux.smoke_pie', ['{out}/smoke_pie'], 120, ['PASSED'], env={'SMOKE_ENV': 'yes', 'SMOKE_TEST_HOOKS': '1'},
         debug=('test-hooks',)),
    Case('linux.spawn', ['{out}/spawn'], 120, ['PASSED']),
    Case('linux.vectors', ['{out}/smoke', 'vectors'], 60),
    jit_case('churn', 20000, banks='6:65536'),
    jit_case('kicks', 20000),
    jit_case('smc', 5000, ['5000']),
    jit_case('relink', 5000, ['5000']),
    jit_case('neighbour', 5000, ['5000']),
    jit_case('forms', 2000, ['2000']),
    jit_case('burst', 2000),
    jit_case('dual', 5000, ['5000']),
    # tests/perf: threads of one process that need the translator at once, and code written at run
    # time. Each checks its own results and exits non-zero on a wrong one.
    *[Case(f'perf.{name}', ['{out}/mt', '-b', '300', '-t', '4', name], 60) for name in ('mt.cold', 'mt.poly')],
    *[Case(f'perf.{name}', ['{out}/mt', '-b', '300', '-t', '4', name], 60, banks='4:1048576')
      for name in ('mt.recycle',)],
    *[Case(f'perf.{name}', ['{out}/mtio', '-b', '300', '-t', '4', name], 60)
      for name in ('mt.io', 'mt.io-file', 'mt.io-blocked', 'mt.io-pingpong')],
    *[Case(f'perf.jit.{name}', ['{out}/perf_jit', '-b', '300', f'jit.{name}'], 60)
      for name in ('patch', 'patch-mt', 'emit', 'dual')],
    Case('perf.java-mt', ['java', '-cp', '{out}', 'Mt'], 180, large=True, needs=('java',), expected='java-mt'),
    Case('perf.jsc-mt', ['jsc', str(PERF / 'jsc_mt.js')], 180, large=True, needs=('jsc',), expected='jsc-mt'),
    Case('perf.node-mt', ['node', str(PERF / 'node_mt.js')], 180, large=True, needs=('node',), expected='node-mt'),
    # Go: asynchronous preemption (SIGURG), GC, timers, net/http on loopback (tests/elf-runtime/go_fixtures.py).
    Case('go.preempt', ['{out}/go_preempt_x86_64.elf'], 90, ['Go async preemption and GC OK'], large=True,
         env={'GOMAXPROCS': '2', 'GODEBUG': 'asyncpreemptoff=0'}),
    *[Case(f'go.stress-{procs}', ['{out}/go_stress_x86_64.elf'], 300,
           ['go-stress total=20000223000 http=5e7578182c6c7948'], large=True,
           env={'GOMAXPROCS': str(procs), 'GODEBUG': 'asyncpreemptoff=0'}) for procs in (2, 4)],
]
BY_NAME = {case.name: case for case in CASES}
CONDITIONS = ('idle', 'load', 'banks')


def zig():
    return os.environ.get('ZIG', 'zig')


def build(out):
    out.mkdir(parents=True, exist_ok=True)
    subprocess.run(['sh', str(ROOT / 'runtime/tools/build_linux.sh'), str(out)], check=True, stdout=subprocess.DEVNULL,
                   env={**os.environ, 'ZIG': zig()})
    static = [zig(), 'cc', '-target', 'x86_64-linux-musl', '-O1', '-static']
    for name, source, extra in (('smoke', LINUX / 'smoke.c', []), ('smoke_pie', LINUX / 'smoke.c', ['-fPIE', '-pie']),
                                ('spawn', LINUX / 'spawn.c', []), ('jit', LINUX / 'jit.c', []),
                                ('mt', PERF / 'mt.c', ['-O2', '-pthread']), ('mtio', PERF / 'mtio.c', ['-O2', '-pthread']),
                                ('perf_jit', PERF / 'jit.c', ['-O2', '-pthread'])):
        subprocess.run([*static, *extra, str(source), '-o', str(out / name)], check=True)
    if shutil.which('go'):
        subprocess.run([sys.executable, str(ELF / 'go_fixtures.py'), str(out), '--arch', 'x86_64'], check=True,
                       stdout=subprocess.DEVNULL)
    if shutil.which('javac'):
        subprocess.run(['javac', '-d', str(out), str(PERF / 'Mt.java')], check=True)
    # What the self-checking programs print natively: the line a run under the worker must print.
    expected = {}
    for case in CASES:
        if case.expected and all(shutil.which(program) for program in case.needs):
            result = subprocess.run(argv_of(case, out), capture_output=True, text=True, timeout=600)
            checks = [line for line in result.stdout.splitlines() if line.startswith('check ')]
            if result.returncode or not checks:
                sys.exit(f'{case.name}: the native run failed:\n{result.stdout}{result.stderr}')
            expected[case.expected] = checks[-1]
    (out / 'expected.json').write_text(json.dumps(expected, indent=1) + '\n')
    print(f'built {out}')


def argv_of(case, out):
    argv = [part.replace('{out}', str(out)) for part in case.argv]
    if argv[0] in case.needs:
        argv[0] = shutil.which(argv[0])
    return argv


def available(case, out):
    if any(not shutil.which(program) for program in case.needs):
        return False
    return all(Path(part).exists() for part in argv_of(case, out) if part.startswith(str(out)))


def snapshot_hang(pgid, path):
    """Each thread's state, kernel stack and system call of the process group PGID, into PATH."""
    lines = []
    for pid in sorted(int(entry) for entry in os.listdir('/proc') if entry.isdigit()):
        try:
            if os.getpgid(pid) != pgid:
                continue
            command = Path(f'/proc/{pid}/cmdline').read_bytes().replace(b'\0', b' ').decode(errors='replace')
        except (OSError, ProcessLookupError):
            continue
        lines.append(f'== pid {pid}: {command}')
        try:
            tasks = sorted(int(task) for task in os.listdir(f'/proc/{pid}/task'))
        except OSError:
            continue
        for tid in tasks:
            base = f'/proc/{pid}/task/{tid}'
            fields = []
            for name in ('stat', 'syscall', 'wchan', 'stack'):
                try:
                    fields.append(f'{name}: ' + Path(f'{base}/{name}').read_text(errors='replace').strip())
                except OSError:
                    pass
            lines.append(f'-- tid {tid}\n' + '\n'.join(fields))
    Path(path).write_text('\n'.join(lines) + '\n')


def run_one(case, condition, index, out, worker, expected, fail_dir):
    env = dict(os.environ)
    banks = case.banks
    if condition == 'banks':
        banks = LARGE_BANKS if case.large else case.banks or SMALL_BANKS
    # The host's own root, and the caller's environment under the case's.
    options = ['--env-host', *[word for item in case.env.items() for word in ('-e', '='.join(item))]]
    for switch in (*case.debug, *([f'shadow-banks={banks}'] if banks else [])):
        options += ['--debug', switch]
    argv = [str(worker), 'run', *options, '--root', '/', *argv_of(case, out)]
    start = time.monotonic()
    process = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, stdin=subprocess.DEVNULL,
                               env=env, cwd=str(out), start_new_session=True)
    tag = f'{case.name}-{condition}-{index}'
    hung = False
    try:
        stdout, stderr = process.communicate(timeout=case.limit(condition))
    except subprocess.TimeoutExpired:
        hung = True
        fail_dir.mkdir(exist_ok=True)
        snapshot_hang(process.pid, fail_dir / f'{tag}.threads')
        os.killpg(process.pid, signal.SIGKILL)
        stdout, stderr = process.communicate()
    try:
        os.killpg(process.pid, signal.SIGKILL)  # what the guest left behind
    except ProcessLookupError:
        pass
    seconds = time.monotonic() - start
    text = stdout.decode(errors='replace')
    status = process.returncode
    if hung:
        verdict = 'hang'
    elif status < 0:
        verdict = f'signal {signal.Signals(-status).name}'
    elif status > 128 and status - 128 < 65 and status != case.status:
        verdict = f'exit {status} ({signal.Signals(status - 128).name if status - 128 in signal.valid_signals() else "?"})'
    elif status != case.status:
        verdict = f'exit {status}'
    else:
        verdict = 'ok'
        required = list(case.lines)
        if case.expected:
            required.append(re.escape(expected.get(case.expected, '<no native result>')))
        lines = text.splitlines()
        missing = [pattern for pattern in required if not any(re.fullmatch(pattern, line) for line in lines)]
        if missing:
            verdict = 'wrong'
    if verdict != 'ok':
        fail_dir.mkdir(exist_ok=True)
        (fail_dir / f'{tag}.out').write_bytes(stdout)
        (fail_dir / f'{tag}.err').write_bytes(stderr)
    return {'case': case.name, 'condition': condition, 'index': index, 'verdict': verdict, 'status': status,
            'seconds': round(seconds, 2)}


class Load:
    """One native busy loop per CPU, at the sweep's own priority."""

    def __init__(self):
        self.processes = []

    def __enter__(self):
        for _ in range(os.cpu_count() or 1):
            self.processes.append(subprocess.Popen([sys.executable, '-c', 'while True: pass']))
        return self

    def __exit__(self, *exc):
        for process in self.processes:
            process.kill()
            process.wait()


def run(args):
    out = Path(args.out).resolve()
    worker = Path(args.worker).resolve() if args.worker else out / 'vmia'
    expected = json.loads((out / 'expected.json').read_text()) if (out / 'expected.json').exists() else {}
    cases = [case for case in CASES if not args.only or any(fnmatch.fnmatch(case.name, glob) for glob in args.only)]
    skipped = [case.name for case in cases if not available(case, out)]
    if skipped:
        print('skipped (program missing):', ' '.join(skipped), flush=True)
    cases = [case for case in cases if case.name not in skipped]
    results = out / f'results-{args.tag}.jsonl'
    fail_dir = out / 'fail'
    deadline = time.monotonic() + args.minutes * 60 if args.minutes else None
    lock = threading.Lock()
    for condition in args.condition.split(','):
        if condition not in CONDITIONS:
            sys.exit(f'unknown condition {condition}')
        work = [(case, index) for index in range(args.count) for case in cases]
        position = 0
        failures = 0

        def worker_thread():
            nonlocal position, failures
            while True:
                with lock:
                    if position == len(work) or (deadline and time.monotonic() > deadline):
                        return
                    case, index = work[position]
                    position += 1
                result = run_one(case, condition, index, out, worker, expected, fail_dir)
                result['tag'] = args.tag
                with lock:
                    with results.open('a') as file:
                        file.write(json.dumps(result) + '\n')
                    if result['verdict'] != 'ok':
                        failures += 1
                        print(f"FAIL {result['case']} [{condition} #{index}]: {result['verdict']} "
                              f"({result['seconds']} s)", flush=True)

        context = Load() if condition == 'load' else None
        if context:
            context.__enter__()
        try:
            threads = [threading.Thread(target=worker_thread) for _ in range(args.jobs)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
        finally:
            if context:
                context.__exit__(None, None, None)
        print(f'{condition}: {position} runs, {failures} failed', flush=True)
    report(argparse.Namespace(out=args.out, tag=args.tag))


def report(args):
    out = Path(args.out)
    rows = {}
    for path in sorted(out.glob('results-*.jsonl')):
        for line in path.read_text().splitlines():
            result = json.loads(line)
            if args.tag and result.get('tag') != args.tag:
                continue
            row = rows.setdefault((result['case'], result['condition']), {'runs': 0, 'failed': {}, 'seconds': 0})
            row['runs'] += 1
            row['seconds'] += result['seconds']
            if result['verdict'] != 'ok':
                row['failed'][result['verdict']] = row['failed'].get(result['verdict'], 0) + 1
    print(f"{'case':28} {'condition':9} {'runs':>5} {'failed':>6}  mean s  failures")
    for (case, condition), row in sorted(rows.items()):
        failed = sum(row['failed'].values())
        what = ', '.join(f'{verdict} x{count}' for verdict, count in sorted(row['failed'].items()))
        print(f"{case:28} {condition:9} {row['runs']:5} {failed:6}  {row['seconds'] / row['runs']:6.1f}  {what}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    command = commands.add_parser('build')
    command.add_argument('out')
    command = commands.add_parser('run')
    command.add_argument('out')
    command.add_argument('--only', nargs='*', help='glob patterns of case names')
    command.add_argument('--condition', default='idle,load,banks')
    command.add_argument('--count', type=int, default=20)
    command.add_argument('--jobs', type=int, default=1)
    command.add_argument('--minutes', type=float, help='stop starting runs after this long (per sweep)')
    command.add_argument('--worker', help='default: OUT/vmia')
    command.add_argument('--tag', default='sweep', help='names the results file, to keep sweeps apart')
    command = commands.add_parser('report')
    command.add_argument('out')
    command.add_argument('--tag')
    commands.add_parser('list')
    args = parser.parse_args()
    if args.command == 'build':
        build(Path(args.out).resolve())
    elif args.command == 'run':
        run(args)
    elif args.command == 'report':
        report(args)
    else:
        for case in CASES:
            print(f"{case.name:28} {' '.join(case.argv)}")


if __name__ == '__main__':
    main()
