#!/usr/bin/env python3
"""The performance benchmark suite of vmia (tests/perf/README.md).

    bench.py list
    bench.py run [--matrix full|main|ci|five] [--cases PATTERN...] --out DIR [comparator options]
    bench.py report DIR/results.json [--out REPORT.md]
    bench.py gate --out DIR [--update]

`run` builds the Linux worker and the guest programs into DIR, runs the cases against every
comparator configuration that can run them and writes DIR/results.json (schema vmia-perf/1).
`report` turns a results file into Markdown. `gate` is check P of runtime/tools/check_build.sh: a
fixed subset, native and vmia only, compared by ratio to native with baseline/linux-x86_64.json.

Needs an x86-64 Linux host, root (the native comparator runs rootfs cases in a chroot), zig for the
static musl guest programs (ZIG) and a host C compiler (CC, default cc);
WORKER_CC builds the worker with another compiler (runtime/tools/build_linux.sh).
`run --matrix ci` is the performance matrix's set (README.md, "The performance matrix"): native
and vmia only, on an x86-64 or AArch64 Linux host; with --rootless it needs no root (native runs
the run's own programs in place); with --wasm-node NODE vmia.wasm in Node as well (x86-64 hosts).
`run --matrix five` is "same source, five ways" (README.md): five.c's workloads natively, under the
Linux worker, in vmia's native wasm32 channel and as the x86-64 ELF in vmia.wasm (both in Node), and
as plain WASI in Node and in Wasmtime; it needs Node and the packages of five-requirements.txt.
"""

import argparse
import bisect
import contextlib
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import resource
import select
import shutil
import signal
import stat
import statistics
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parent.parent
sys.path.insert(0, str(HERE))

ARCH = platform.machine()

import memory  # noqa: E402
import runners  # noqa: E402
import workloads  # noqa: E402

SCHEMA = 'vmia-perf/1'
BASELINE = HERE / 'baseline' / 'linux-x86_64.json'
DEFAULT_CACHE = Path.home() / '.cache' / 'vmia-perf'
STATS_PREFIX = 'vmia-x86-shadow: stats '
COUNTS_PREFIX = 'vmia-x86-shadow: counts '
PROBE_EVERY = 4        # cases between noise probes
PROBE_DRIFT = 0.05     # probe drift that marks the results in between noisy
# The gate (README, "Regression gate").
GATE_FAIL = 1.75
GATE_WARN = 1.25
GATE_IMPROVED = 0.6


class CaseFailed(Exception):
    pass


# ---------------------------------------------------------------------------------------------
# The machine and the build


def run_text(argv, **kwargs):
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=60, **kwargs).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ''


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


X86_64_LEVELS = (
    ('v2', {'cx16', 'lahf_lm', 'popcnt', 'sse4_1', 'sse4_2', 'ssse3'}),
    ('v3', {'avx', 'avx2', 'bmi1', 'bmi2', 'f16c', 'fma', 'abm', 'movbe', 'xsave'}),
    ('v4', {'avx512f', 'avx512bw', 'avx512cd', 'avx512dq', 'avx512vl'}),
)


def describe_host():
    """The `host` block of a result (README, "What every result records")."""
    cpuinfo = Path('/proc/cpuinfo').read_text()
    model, flags = '', set()
    for line in cpuinfo.splitlines():
        if line.startswith('model name') and not model:
            model = line.split(':', 1)[1].strip()
        elif line.startswith('flags') and not flags:
            flags = set(line.split(':', 1)[1].split())
    if not model:
        # AArch64's /proc/cpuinfo names no model; lscpu names the core (Neoverse-N2).
        for line in run_text(['lscpu']).splitlines():
            if line.strip().startswith('Model name:'):
                model = line.split(':', 1)[1].strip()
                break
    level = 'v1'
    for name, needed in X86_64_LEVELS:
        if not needed <= flags:
            break
        level = name
    meminfo = dict(line.split(':', 1) for line in Path('/proc/meminfo').read_text().splitlines())
    os_name = ''
    if Path('/etc/os-release').exists():
        for line in Path('/etc/os-release').read_text().splitlines():
            if line.startswith('PRETTY_NAME='):
                os_name = line.split('=', 1)[1].strip('"')
    virtualization = run_text(['systemd-detect-virt']) or ('hypervisor' if 'hypervisor' in flags else 'none')
    return {
        'os': os_name or platform.system(), 'kernel': platform.release(), 'arch': platform.machine(),
        'virtualization': virtualization, 'hypervisor_bit': 'hypervisor' in flags, 'cpu': model,
        'x86_64_level': level, 'cpus': os.cpu_count(), 'memory_kib': int(meminfo['MemTotal'].split()[0]),
        'pmu': Path('/sys/bus/event_source/devices/cpu').exists(),
        'cpufreq': Path('/sys/devices/system/cpu/cpu0/cpufreq').exists(),
    }


def describe_build(worker, zig, cc):
    status = run_text(['git', '-C', str(REPOSITORY), 'status', '--porcelain', '--untracked-files=no'])
    return {
        'commit': run_text(['git', '-C', str(REPOSITORY), 'rev-parse', 'HEAD']), 'dirty': bool(status),
        'worker_sha256': sha256(worker), 'zig': run_text([zig, 'version']),
        'cc': run_text([cc, '--version']).splitlines()[0] if run_text([cc, '--version']) else '',
        'python': platform.python_version(),
    }


def load():
    """Load averages and runnable/total tasks, from /proc/loadavg."""
    fields = Path('/proc/loadavg').read_text().split()
    running, total = fields[3].split('/')
    return {'loadavg': [float(x) for x in fields[:3]], 'runnable': int(running), 'tasks': int(total)}


# ---------------------------------------------------------------------------------------------
# Building the worker and the guest programs


def build_five(out, zig, run_dir):
    """five.c (README.md, "Same source, five ways"), one program per workload, built four ways from
    the same source and flags (-O2): a static ELF for the host at /bench/run/five-NAME (native and
    vmia-shadow), the x86-64 ELF vmia.wasm runs (the same file on an x86-64 host; on an AArch64 host
    five-NAME.x86_64 beside it), the wasm32 build of vmia's native channel (vmia-cc,
    five-NAME.vmia.wasm beside it, in the pack) and the plain WASI build (zig's wasm32-wasi, in
    OUT/five, outside the root: wasi-node and wasmtime run it). Returns what the run records."""
    five = out / 'five'
    shutil.rmtree(five, ignore_errors=True)
    five.mkdir(parents=True)
    corpus = five / 'five_corpus.h'
    made = subprocess.run([sys.executable, str(HERE / 'five_corpus.py'), str(corpus)], check=True,
                          capture_output=True, text=True).stdout.strip()
    sdk = out / 'wasm-sdk'
    subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_guest_wasm_sdk.sh'), str(sdk)], check=True,
                   env={**os.environ, 'ZIG': zig}, stdout=subprocess.DEVNULL)
    includes = ['-I', str(HERE), '-I', str(REPOSITORY / 'runtime/third_party/zstd'), '-I', str(five)]
    for name in workloads.FIVE_WORKLOADS:
        flags = ['-O2', f'-DFIVE_{name.upper().replace("-", "_")}', *includes, str(HERE / 'five.c')]
        target = run_dir / f'five-{name}'
        subprocess.run([zig, 'cc', '-target', f'{ARCH}-linux-musl', '-static', *flags, '-o', str(target)], check=True,
                       stderr=subprocess.DEVNULL)
        if ARCH != 'x86_64':
            subprocess.run([zig, 'cc', '-target', 'x86_64-linux-musl', '-static', *flags, '-o', f'{target}.x86_64'],
                           check=True, stderr=subprocess.DEVNULL)
        subprocess.run([str(sdk / 'bin/vmia-cc'), *flags, '-o', f'{target}.vmia.wasm'], check=True,
                       env={**os.environ, 'ZIG': zig}, stderr=subprocess.DEVNULL)
        if not any(case.name == f'five.{name}' and 'wasi' in case.na for case in workloads.FIVE):
            subprocess.run([zig, 'cc', '-target', 'wasm32-wasi', *flags, '-o', str(five / f'five-{name}.wasi.wasm')],
                           check=True, stderr=subprocess.DEVNULL)
    return {'five': five, 'five_corpus': made}


def build(out, zig, cc, rootfs, wine, wasm=False, five=False):
    """Builds into OUT and returns the paths the runners need. OUT/root is the bench root (static
    programs at /bench/run); OUT/host the programs linked against the host's C library. FIVE: also
    the five set's programs (build_five)."""
    out.mkdir(parents=True, exist_ok=True)
    # The worker as runtime/tools/build_linux.sh builds it (against musl), or with WORKER_CC; CC
    # is the host programs' compiler.
    worker_env = {key: value for key, value in os.environ.items() if key != 'CC'}
    worker_env['ZIG'] = zig
    if os.environ.get('WORKER_CC'):
        worker_env['CC'] = os.environ['WORKER_CC']
    subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_linux.sh'), str(out / 'build'),
                    *(['--arch', 'aarch64'] if ARCH == 'aarch64' else [])], check=True, env=worker_env)
    root = out / 'root'
    run_dir = root / 'bench/run'
    for directory in (run_dir, root / 'bench/work', root / 'proc', root / 'dev', root / 'tmp'):
        directory.mkdir(parents=True, exist_ok=True)
    static = [('micro', 'micro.c', []), ('hello', 'hello.c', []), ('hello-pie', 'hello.c', ['-fPIE', '-pie']),
              ('calls', 'calls.c', []), ('forks', 'forks.c', []), ('jit', 'jit.c', []),
              ('mt', 'mt.c', []), ('mtio', 'mtio.c', [])]
    for name, source, flags in static:
        subprocess.run([zig, 'cc', '-target', f'{ARCH}-linux-musl', '-O2', '-static', *flags, str(HERE / source),
                        '-o', str(run_dir / name)], check=True)
    built_five = build_five(out, zig, run_dir) if five else {}
    # The tree io.walk-image walks, made once (micro -m).
    tree = root / 'bench/tree'
    shutil.rmtree(tree, ignore_errors=True)
    subprocess.run([str(run_dir / 'micro'), '-m', str(tree)], check=True)
    host = out / 'host'
    host.mkdir(exist_ok=True)
    for name, source in (('hello-glibc', 'hello.c'), ('forks-dynamic', 'forks.c')):
        subprocess.run([cc, '-O2', str(HERE / source), '-o', str(host / name)], check=True)
    for script in ('pyloop.py', 'php_jit.php', 'jsc_mt.js'):
        shutil.copy(HERE / script, host / script)
    # jit.java, mt.java: the classes next to the host's programs (no JDK: the cases fail, saying so).
    if shutil.which('javac'):
        subprocess.run(['javac', '-d', str(host), str(HERE / 'Jit.java'), str(HERE / 'Mt.java')], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if rootfs:
        # The rootfs gets the same /bench/run and the current workload scripts.
        shutil.rmtree(rootfs / 'bench/run', ignore_errors=True)
        shutil.copytree(run_dir, rootfs / 'bench/run')
        (rootfs / 'bench/work').mkdir(exist_ok=True)
        for script in ('app.sh', 'pyloop.py', 'node_loop.js', 'node_jit.js', 'node_wasm.js', 'node_mt.js'):
            shutil.copy(HERE / script, rootfs / 'bench' / script)
    built = {'worker': out / 'build/vmia', 'root': root, 'host': host, **built_five}
    if wasm:
        # vmia.wasm, and the bench root packed as its image (runners.VmiaWasm), before any run
        # writes into the root.
        wasm_env = {**worker_env}
        wasm_env.pop('CC', None)
        subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_wasm.sh'), str(out / 'wasm')], check=True,
                       env=wasm_env, stdout=subprocess.DEVNULL)
        sys.path.insert(0, str(REPOSITORY / 'runtime/tools'))
        from pack_rootfs import pack_rootfs
        pack = out / 'wasm/bench.pack'
        pack_rootfs(root, pack.resolve(), ('.',))
        built['wasm'] = out / 'wasm/vmia.wasm'
        built['wasm_pack'] = pack
    if wine:
        subprocess.run(['sh', str(REPOSITORY / 'runtime/tools/build_windows.sh'), str(out / 'win'),
                        '--zig', zig, '--engine-test'], check=True, stdout=subprocess.DEVNULL)
        built['wine_worker'] = out / 'win/vmia-engine-test.exe'
    return built


class RootDevices:
    """Gives the bench and alpine roots what native programs chrooted there need: device nodes
    of their own (made with mknod, never a bind mount of the host's /dev: removing a run
    directory with `rm -rf` while a bind mount is in it would empty the host's /dev) and a /proc
    mounted for the run. The worker, runsc and QEMU bring their own or look past the root."""
    DEVICES = {'null': (1, 3), 'zero': (1, 5), 'full': (1, 7), 'random': (1, 8), 'urandom': (1, 9),
               'tty': (5, 0)}

    def __init__(self, directories):
        self.directories = directories
        self.mounted = []

    def __enter__(self):
        for directory in self.directories:
            dev = Path(directory) / 'dev'
            dev.mkdir(exist_ok=True)
            if os.path.ismount(dev):
                raise SystemExit(f'bench: {dev} is a mount point (a bind mount left by an older run?); unmount it')
            for name, (major, minor) in self.DEVICES.items():
                node = dev / name
                if not node.is_char_device():
                    node.unlink(missing_ok=True)
                    os.mknod(node, 0o666 | stat.S_IFCHR, os.makedev(major, minor))
                    node.chmod(0o666)
            proc = Path(directory) / 'proc'
            proc.mkdir(exist_ok=True)
            if not os.path.ismount(proc):
                subprocess.run(['mount', '-t', 'proc', 'proc', str(proc)], check=True)
                self.mounted.append(proc)
        return self

    def __exit__(self, *exc):
        for target in reversed(self.mounted):
            subprocess.run(['umount', '-l', str(target)], check=False)


# ---------------------------------------------------------------------------------------------
# Measuring one run


class Context:
    """What a measurement needs besides the case and the runner."""

    def __init__(self, roots, host_dir, budget_ms, pins, lock=None):
        self.roots = roots
        self.host_dir = host_dir
        self.budget_ms = budget_ms
        self.pins = pins
        self.lock = lock

    @contextlib.contextmanager
    def quiet(self):
        """Holds the --lock file (flock) for one run, so that a machine whose heavy jobs share that
        lock is quiet while it is measured, and none of them waits longer than one run."""
        if not self.lock:
            yield
            return
        with open(self.lock, 'a') as f:
            fcntl.flock(f, fcntl.LOCK_EX)
            try:
                yield
            finally:
                fcntl.flock(f, fcntl.LOCK_UN)


def expand(case, ctx, work):
    values = {'budget': str(ctx.budget_ms), 'host_run': str(ctx.host_dir), 'work': work or ''}
    return [arg.format(**values) for arg in case.argv]


def start(runner, case, ctx, argv, debug=None, stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, profile=None,
          wrap=None):
    cwd = '/' if case.root != 'host' else str(ctx.host_dir)
    launch = runner.launch(argv, case.root, cwd, case.env, (*case.debug, *(debug or ())))
    cpus = ctx.pins[runner.pin or case.pin]
    if wrap:
        launch.argv = [*wrap, *launch.argv]
    if profile:
        # Time sampling only: this VM exposes no hardware PMU (README, "Profiles").
        launch.argv = [perf_binary(), 'record', '-q', '-e', 'cpu-clock', '-F', '4000', '-o', str(profile), '--',
                       *launch.argv]

    def preexec():
        os.sched_setaffinity(0, cpus)
        launch.preexec()
    process = subprocess.Popen(launch.argv, env=launch.env, cwd=launch.cwd, preexec_fn=preexec, stdin=stdin,
                               stdout=subprocess.PIPE, stderr=stderr)
    return process, launch


def finish(process, launch, timeout):
    try:
        out, err = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()
        launch.finish()
        raise CaseFailed(f'timed out after {timeout} s')
    launch.finish()
    out = out.decode(errors='replace') if out else ''
    err = err.decode(errors='replace') if err else ''
    if process.returncode:
        raise CaseFailed(f'exit status {process.returncode}: {(err or out).strip()[-300:]}')
    return out, err


def work_dir(case, ctx):
    """A fresh work directory for a wall-clock case, as a guest path and a host path."""
    if case.root == 'host':
        return None, None
    guest = f'{workloads.WORK}/{case.name}-{uuid.uuid4().hex[:8]}'
    host = Path(runners.guest_to_host(guest, ctx.roots[case.root]))
    host.mkdir(parents=True)
    return guest, host


def parse_stats(stderr):
    """The engine statistics of the last process that printed them (the first process exits last)."""
    lines = [line for line in stderr.splitlines() if line.startswith(STATS_PREFIX)]
    if not lines:
        return None
    stats = dict(pair.split('=', 1) for pair in lines[-1][len(STATS_PREFIX):].split())
    # The counting build's line follows the statistics (README, "Comparing builds").
    counts = [line for line in stderr.splitlines() if line.startswith(COUNTS_PREFIX)]
    if counts:
        stats.update(pair.split('=', 1) for pair in counts[-1][len(COUNTS_PREFIX):].split())
    stats = {k: int(v) for k, v in stats.items()}
    stats['processes_reporting'] = len(lines)
    return stats


# The host's counts of a run (Case.host_counts): perf's tracepoints, for the whole process tree.
HOST_COUNTS = {'syscalls:sys_enter_mprotect': 'host_mprotect', 'signal:signal_deliver': 'host_signals',
               'page-faults': 'host_page_faults'}


def host_counts(case, runner, ctx, debug):
    """One unmeasured run of CASE under `perf stat` counting HOST_COUNTS: {name: count}, or {'error': text}."""
    directory = Path(ctx.host_dir).parent / 'state'
    directory.mkdir(parents=True, exist_ok=True)
    output = directory / f'counts-{uuid.uuid4().hex[:8]}.csv'
    prefix = [perf_binary(), 'stat', '-x', ',', '-o', str(output), '-e', ','.join(HOST_COUNTS), '--']
    try:
        measure(case, runner, ctx, debug=debug, wrap=prefix)
        counts = {}
        for line in output.read_text().splitlines():
            fields = line.split(',')
            if len(fields) > 2 and fields[2] in HOST_COUNTS and fields[0].isdigit():
                counts[HOST_COUNTS[fields[2]]] = int(fields[0])
        return counts or {'error': 'perf stat counted nothing'}
    except (CaseFailed, OSError) as error:
        return {'error': str(error)}
    finally:
        output.unlink(missing_ok=True)


def measure(case, runner, ctx, debug=None, profile=None, wrap=None):
    """One run of CASE under RUNNER: {'value': number in case.unit, 'extra': {...}, 'stderr': text}.
    With PROFILE, the run is sampled by perf into that file; WRAP is a command the run's host command
    is started under (perf stat)."""
    guest_work, host_work = work_dir(case, ctx) if case.timing == 'wall' else (None, None)
    argv = expand(case, ctx, guest_work)
    try:
        if case.timing == 'self':
            began = time.perf_counter_ns()
            process, launch = start(runner, case, ctx, argv, debug, profile=profile, wrap=wrap)
            out, err = finish(process, launch, case.timeout)
            extra = {'exit_ms': (time.perf_counter_ns() - began) / 1e6} if case.exit_time else {}
            for line in out.splitlines():
                words = line.split()
                if words and words[0] == case.key:
                    value = float(words[case.column])
                    if case.throughput:
                        value = (1 << 20) * 1e3 / value  # ns per MiB -> MB/s
                    got = {'value': value, 'extra': extra, 'stderr': err}
                    if case.check is not None:
                        got['check'] = words[case.check]
                    return got
            raise CaseFailed(f'no "{case.key}" line in the output: {out.strip()[-200:]}')
        if case.timing == 'start':
            began = time.perf_counter_ns()
            process, launch = start(runner, case, ctx, argv, debug, profile=profile)
            ready, _, _ = select.select([process.stdout], [], [], case.timeout)
            first = time.perf_counter_ns()
            if not ready:
                process.kill()
            out, err = finish(process, launch, case.timeout)
            ended = time.perf_counter_ns()
            if not ready or not out:
                raise CaseFailed('no output')
            return {'value': (first - began) / 1e6, 'extra': {'exit_ms': (ended - began) / 1e6}, 'stderr': err}
        if case.timing == 'wall':
            before = resource.getrusage(resource.RUSAGE_CHILDREN)
            began = time.perf_counter_ns()
            process, launch = start(runner, case, ctx, argv, debug, profile=profile)
            out, err = finish(process, launch, case.timeout)
            ended = time.perf_counter_ns()
            after = resource.getrusage(resource.RUSAGE_CHILDREN)
            cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
            return {'value': (ended - began) / 1e6, 'extra': {'children_cpu_ms': cpu * 1e3}, 'stderr': err}
        if case.timing == 'memory':
            return measure_memory(case, runner, ctx, argv, debug, profile)
        raise ValueError(case.timing)
    finally:
        if host_work:
            shutil.rmtree(host_work, ignore_errors=True)


def measure_memory(case, runner, ctx, argv, debug, profile):
    started = []
    try:
        for _ in range(case.instances):
            started.append(start(runner, case, ctx, argv, debug, stdin=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                 profile=profile and f'{profile}.{len(started)}'))
        deadline = time.monotonic() + case.timeout
        for process, _ in started:
            line = b''
            while not line.startswith(b'ready'):
                ready, _, _ = select.select([process.stdout], [], [], max(0.0, deadline - time.monotonic()))
                line = process.stdout.readline() if ready else b''
                if not ready or (not line and process.poll() is not None):
                    raise CaseFailed('the processes did not get ready')
        time.sleep(0.2)
        sums = memory.tree([process.pid for process, _ in started])
    finally:
        for process, launch in started:
            try:
                process.stdin.close()
            except OSError:
                pass
        for process, launch in started:
            try:
                process.wait(timeout=60)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            launch.finish()
    statuses = [process.returncode for process, _ in started]
    if any(statuses):
        raise CaseFailed(f'exit status {statuses}')
    return {'value': sums['Pss'] / case.processes,
            'extra': {'rss_kib': sums['Rss'], 'pss_kib': sums['Pss'], 'private_kib': sums['Private'],
                      'commit_kib': sums['Commit'], 'host_processes': sums['processes'],
                      'address_spaces': sums['address_spaces']},
            'stderr': ''}


# ---------------------------------------------------------------------------------------------
# Comparator configurations


def make_runners(args, built, roots, state):
    """(main configurations, extra configurations): the extra ones (CPU baselines, wine) only run
    the cases README.md's matrix crosses them with."""
    worker = built['worker']
    main = [runners.Native(roots, chroot=not getattr(args, 'rootless', False)),
            runners.Vmia(worker, roots, 'host', cpu_option=ARCH == 'x86_64')]
    extra = []
    if args.matrix == 'gate':
        return main, extra
    if args.matrix == 'five':
        # Same source, five ways (README.md): the x86-64 ELF in vmia.wasm on any host (an AArch64
        # host's native build is not x86-64: the x86-64 build of the same source stands in).
        x86 = '' if ARCH == 'x86_64' else '.x86_64'
        embedder = REPOSITORY / 'runtime/embed/js/node.mjs'
        main += [runners.VmiaWasm32(args.wasm_node, embedder, built['wasm'], built['wasm_pack']),
                 runners.Wasi('node', built['five'], node=args.wasm_node),
                 runners.Wasi('wasmtime', built['five'], python=sys.executable),
                 runners.VmiaWasm(args.wasm_node, embedder, built['wasm'], built['wasm_pack'], program_suffix=x86)]
        if getattr(args, 'configs', None):
            keep = set(args.configs) | {'native'}
            main = [runner for runner in main if runner.label in keep]
        return main, extra
    if 'wasm' in built:
        main.append(runners.VmiaWasm(args.wasm_node, REPOSITORY / 'runtime/embed/js/node.mjs', built['wasm'],
                                     built['wasm_pack']))
    if args.matrix == 'ci':
        # The performance matrix: native and vmia only (README.md, "The performance matrix").
        if getattr(args, 'configs', None):
            keep = set(args.configs) | {'native'}
            main = [runner for runner in main if runner.label in keep]
        return main, extra
    # Other builds of the workers, for A/B comparisons interleaved within one run (README,
    # "Comparing builds").
    for name, path in named_paths(getattr(args, 'worker', None)):
        main.append(runners.Vmia(path, roots, 'host', name=name))
    for name, path in named_paths(getattr(args, 'wine_worker', None)):
        extra.append(runners.VmiaWine(path, args.wine, args.wineprefix, roots, 'host', name=name))
    main += [runners.Runsc(args.runsc, 'systrap', roots, state / 'runsc'),
             runners.Runsc(args.runsc, 'ptrace', roots, state / 'runsc'),
             runners.Qemu(args.qemu, roots)]
    if args.firecracker or args.kernel:
        main.append(runners.Firecracker(args.firecracker, args.kernel, roots, state / 'firecracker'))
    if args.matrix == 'full':
        for cpu in ('x86-64-v2', 'x86-64-v3'):
            extra.append(runners.Vmia(worker, roots, cpu))
        if 'wine_worker' in built:
            extra.append(runners.VmiaWine(built['wine_worker'], args.wine, args.wineprefix, roots, 'host'))
    if getattr(args, 'configs', None):
        # native stays: every ratio is to it.
        keep = set(args.configs) | {'native'}
        main = [runner for runner in main if runner.label in keep]
        extra = [runner for runner in extra if runner.label in keep]
    return main, extra


def named_paths(values):
    """LABEL=PATH arguments as (label, absolute path) pairs."""
    pairs = []
    for value in values or ():
        name, _, path = value.partition('=')
        if not name or not path:
            raise SystemExit(f'bench: {value!r} is not LABEL=PATH')
        pairs.append((name, Path(path).resolve()))
    return pairs


def configs_for(case, main, extra):
    chosen = list(main)
    for runner in extra:
        if runner.family == 'vmia-wine':
            if case.wine:
                chosen.append(runner)
        elif case.group in workloads.SWEEP_GROUPS:
            chosen.append(runner)
    return chosen


def skip_reason(case, runner, roots):
    reason = runner.unavailable()
    if reason:
        return reason
    if case.root not in roots:
        return 'the benchmark rootfs is not built (python3 tests/perf/rootfs.py); offline'
    if runner.family in case.na:
        return case.na[runner.family]
    if case.root not in runner.roots():
        return f'n/a: {runner.label} cannot run programs of the {case.root} root'
    return None


# ---------------------------------------------------------------------------------------------
# Statistics


def summarize(samples):
    ordered = sorted(samples)
    n = len(ordered)
    median = statistics.median(ordered)
    mean = statistics.fmean(ordered)
    # p95 by nearest rank: with 10 samples, the largest but one.
    p95 = ordered[max(0, -(-95 * n // 100) - 1)]
    cv = statistics.pstdev(ordered) / mean if n > 1 and mean else 0.0
    return {'median': median, 'p95': p95, 'min': ordered[0], 'max': ordered[-1], 'cv': round(cv, 4)}


def ratio(case, value, native):
    if not value or not native:
        return None
    return native / value if case.better == 'higher' else value / native


class Probe:
    """The native calibration probe: a fixed spin loop and a fixed system call loop (micro.c)."""

    def __init__(self, micro, cpus, ctx):
        self.micro = micro
        self.cpus = cpus
        self.ctx = ctx
        self.readings = []

    def take(self, label):
        try:
            with self.ctx.quiet():
                out = subprocess.run([str(self.micro), '-b', '100', 'probe.spin', 'sys.getpid'], capture_output=True,
                                     text=True, timeout=60,
                                     preexec_fn=lambda: os.sched_setaffinity(0, self.cpus)).stdout
            values = {line.split()[0]: float(line.split()[1]) for line in out.splitlines()}
        except (OSError, subprocess.SubprocessError, IndexError, ValueError):
            values = {}
        self.readings.append({'at': label, 'time': time.time(), **values, **load()})
        return len(self.readings) - 1

    def drift(self, first, last):
        """Largest relative difference between consecutive probes from FIRST to LAST."""
        worst = 0.0
        for a, b in zip(self.readings[first:last], self.readings[first + 1:last + 1]):
            for key in ('probe.spin', 'sys.getpid'):
                if a.get(key) and b.get(key):
                    worst = max(worst, abs(b[key] - a[key]) / min(a[key], b[key]))
        return worst


# ---------------------------------------------------------------------------------------------
# Running cases


def run_case(case, configs, ctx, args, log):
    """Measures CASE under each configuration: warmups, then repetitions round-robin over the
    configurations. Returns {label: record}."""
    records, active = {}, []
    for runner in configs:
        reason = skip_reason(case, runner, ctx.roots)
        record = {'case': case.name, 'config': runner.config, 'label': runner.label, 'unit': case.unit,
                  'better': case.better}
        if reason:
            records[runner.label] = {**record, 'result': 'SKIP', 'detail': reason}
        else:
            records[runner.label] = {**record, 'result': 'PASS', 'samples': [], 'extra': []}
            active.append(runner)
    repeat = min(args.repeat, case.repeat or args.repeat)
    for repetition in range(args.warmup + repeat):
        for runner in active:
            record = records[runner.label]
            if record['result'] != 'PASS':
                continue
            try:
                with ctx.quiet():
                    got = measure(case, runner, ctx)
            except CaseFailed as error:
                record.update(result='FAIL', detail=str(error))
                log(f'  {case.name} {runner.label}: FAIL {error}')
                continue
            if 'check' in got:
                record.setdefault('check', got['check'])
                if got['check'] != record['check']:
                    record.update(result='FAIL', detail=f'check {got["check"]}, earlier {record["check"]}')
                    continue
            if repetition >= args.warmup:
                record['samples'].append(round(got['value'], 4))
                record['extra'].append({k: round(v, 3) for k, v in got['extra'].items()})
    # One unmeasured run per vmia configuration for the engine's statistics.
    for runner in active:
        record = records[runner.label]
        if record['result'] == 'PASS' and runner.stats_debug():
            try:
                with ctx.quiet():
                    got = measure(case, runner, ctx, debug=runner.stats_debug())
                record['engine_stats'] = parse_stats(got['stderr']) or {}
            except CaseFailed as error:
                record['engine_stats'] = {'error': str(error)}
        if record['result'] == 'PASS' and case.host_counts:
            with ctx.quiet():
                record['host_counts'] = host_counts(case, runner, ctx, runner.stats_debug())
        if record['result'] == 'PASS' and runner.label in (getattr(args, 'perf_record', None) or ()):
            record['profile'] = profile(case, runner, ctx, Path(args.out).resolve() / 'profiles')
    native = records.get('native')
    native_median = statistics.median(native['samples']) if native and native.get('samples') else None
    # A case with a check word: every comparator must have computed what native did.
    native_check = native.get('check') if native and native['result'] == 'PASS' else None
    for record in records.values():
        if native_check and record['result'] == 'PASS' and record.get('check', native_check) != native_check:
            record.update(result='FAIL', detail=f'check {record["check"]}, native {native_check}')
    for record in records.values():
        extras = record.pop('extra', None)
        if record['result'] != 'PASS':
            record.pop('samples', None)
            continue
        record.update(summarize(record['samples']))
        record['noisy'] = record['cv'] > case.noise_limit
        record['native_median'] = native_median
        record['ratio_to_native'] = ratio(case, record['median'], native_median)
        record['ratio_p95'] = ratio(case, record['p95'], native_median)
        if extras and extras[0]:
            record['extra'] = {key: statistics.median(e[key] for e in extras) for key in extras[0]}
    # The time from spawn to exit (Case.exit_time), as a ratio to native's too.
    native_exit = (records.get('native') or {}).get('extra', {}).get('exit_ms')
    for record in records.values():
        exit_ms = record.get('extra', {}).get('exit_ms') if record['result'] == 'PASS' else None
        if exit_ms and native_exit:
            record['exit_ratio_to_native'] = exit_ms / native_exit
    return records


def perf_binary():
    """perf: PERF, else Ubuntu's linux-tools build directly (its /usr/bin/perf wrapper refuses to
    run on a kernel it has no tools package for, though the 6.8 tools work on this one)."""
    if os.environ.get('PERF'):
        return os.environ['PERF']
    builds = sorted(Path('/usr/lib/linux-tools').glob('*/perf'))
    return str(builds[-1]) if builds else 'perf'


def profile(case, runner, ctx, directory):
    """One run under perf (cpu-clock sampling); returns the hottest (share, object, symbol) rows.
    Code the engines translated is anonymous executable memory, which perf shows as [unknown]
    or //anon."""
    directory.mkdir(parents=True, exist_ok=True)
    data = directory / f'{case.name}.{runner.label}.data'
    try:
        with ctx.quiet():
            measure(case, runner, ctx, debug=runner.profile_debug(), profile=data)
    except CaseFailed as error:
        return [{'error': str(error)}]
    if case.timing == 'memory':
        data = Path(f'{data}.0')
    report_text = run_text([perf_binary(), 'report', '-i', str(data), '--stdio', '--no-children', '--sort', 'dso,symbol',
                            '--percent-limit', '1'])
    (directory / f'{case.name}.{runner.label}.txt').write_text(report_text + '\n')
    rows = []
    for line in report_text.splitlines():
        words = line.split()
        if len(words) >= 3 and words[0].endswith('%') and not line.startswith('#'):
            rows.append({'share': float(words[0][:-1]), 'object': words[1], 'symbol': ' '.join(words[2:])})
    kinds = translated_shares(run_text([perf_binary(), 'script', '-i', str(data), '-F', 'pid,ip']))
    if kinds:
        rows.insert(0, {'translated': kinds})
    return rows[:13]


def translated_shares(script_text):
    """The shares (percent of all samples) of samples in translated code by the part of a block
    they fell in, from the names the engine gave its code in perf's map (--debug shadow-perfmap:
    /tmp/perf-PID.map, shadow.KIND.RIP with KIND one of body, lookup, stub, bank), and the share
    elsewhere ('other'). perf itself does not read the map for a bank, which is a memfd's mapping,
    not anonymous memory, so the samples' addresses are looked up here; the maps are removed."""
    samples = []
    for line in script_text.splitlines():
        words = line.split()
        if len(words) == 2:
            try:
                samples.append((int(words[0]), int(words[1], 16)))
            except ValueError:
                pass
    maps = {}
    for pid in {pid for pid, _ in samples}:
        path = Path(f'/tmp/perf-{pid}.map')
        ranges = []
        if path.exists():
            for entry in path.read_text().splitlines():
                start, size, name = entry.split(maxsplit=2)
                ranges.append((int(start, 16), int(size, 16), name))
            path.unlink()
        ranges.sort()
        maps[pid] = ranges
    if not any(maps.values()):
        return {}
    counts = {}
    for pid, ip in samples:
        ranges = maps.get(pid, [])
        at = bisect.bisect_right(ranges, (ip, float('inf'))) - 1
        kind = 'other'
        if at >= 0 and ip < ranges[at][0] + ranges[at][1] and ranges[at][2].startswith('shadow.'):
            kind = ranges[at][2].split('.')[1]
        counts[kind] = counts.get(kind, 0) + 1
    return {kind: round(100.0 * n / len(samples), 2) for kind, n in sorted(counts.items())}


def describe(record):
    if record['result'] != 'PASS':
        return f'{record["result"]} {record.get("detail", "")}'
    r = record.get('ratio_to_native')
    ratio_text = f' x{r:.2f}' if r else ''
    return f'{record["median"]:.4g} {record["unit"]}{ratio_text}{" noisy" if record["noisy"] else ""}'


class Session:
    """A built run directory and its comparator configurations, ready to run cases."""

    def __init__(self, args, out, gate=False):
        self.args = args
        self.zig, self.cc = os.environ.get('ZIG', 'zig'), os.environ.get('CC', 'cc')
        self.rootfs = None
        if not gate and args.rootfs and (Path(args.rootfs) / 'bench/manifest.json').exists():
            self.rootfs = Path(args.rootfs).resolve()
        if getattr(args, 'rootless', False):
            # Without root the benchmark rootfs's programs cannot run natively (runners.Native).
            self.rootfs = None
        want_wine = args.matrix == 'full' and bool(shutil.which(args.wine or 'wine'))
        self.built = build(out, self.zig, self.cc, self.rootfs, want_wine, wasm=bool(getattr(args, 'wasm_node', None)),
                           five=args.matrix == 'five')
        # The tree as it was built, whatever changes while the cases run.
        self.build_info = describe_build(self.built['worker'], self.zig, self.cc)
        self.roots = {'bench': str(self.built['root']), 'host': '/', 'overlay': str(self.built['root']),
                      'image': str(self.built['root'])}
        if self.rootfs:
            self.roots['alpine'] = str(self.rootfs)
        state = out / 'state'
        shutil.rmtree(state, ignore_errors=True)
        state.mkdir(parents=True)
        cpus = sorted(os.sched_getaffinity(0))
        single = {cpus[min(args.pin, len(cpus) - 1)]}
        pair = set(cpus[max(0, min(args.pin, len(cpus) - 2)):][:2])
        self.ctx = Context(self.roots, self.built['host'], args.budget_ms,
                           {'single': single, 'pair': pair, 'all': set(cpus)}, args.lock)
        self.main, self.extra = make_runners(args, self.built, self.roots, state)
        self.probe = Probe(self.built['root'] / 'bench/run/micro', single, self.ctx)

    @staticmethod
    def log(text):
        print(text, file=sys.stderr, flush=True)

    def run(self, cases):
        """Runs CASES; returns their records. A native noise probe runs before the first case and
        after every PROBE_EVERY cases; a drift between two probes marks the results measured
        between them noisy."""
        results, pending = [], []
        devices = [] if getattr(self.args, 'rootless', False) else [self.roots[n] for n in ('bench', 'alpine') if n in self.roots]
        with RootDevices(devices):
            previous = self.probe.take('before')
            for index, case in enumerate(cases):
                records = run_case(case, configs_for(case, self.main, self.extra), self.ctx, self.args, self.log)
                for record in records.values():
                    self.log(f'{case.name:24} {record["label"]:24} {describe(record)}')
                pending.extend(records.values())
                if index % PROBE_EVERY == PROBE_EVERY - 1 or index == len(cases) - 1:
                    current = self.probe.take(f'after {case.name}')
                    drift = round(self.probe.drift(previous, current), 4)
                    for record in pending:
                        if record['result'] == 'PASS':
                            record['probe_drift'] = drift
                            record['noisy'] = record['noisy'] or drift > PROBE_DRIFT
                    results.extend(pending)
                    pending, previous = [], current
        return results

    def close(self):
        for runner in self.main + self.extra:
            runner.close()

    def document(self, results, started):
        args = self.args
        document = {
            'schema': SCHEMA, 'backend': 'linux', 'host': describe_host(),
            'build': self.build_info, 'comparators': {},
            'tools': tools_metadata(args),
            'options': {'matrix': args.matrix, 'rootless': bool(getattr(args, 'rootless', False)),
                        'repeat': args.repeat, 'warmup': args.warmup,
                        'budget_ms': args.budget_ms, 'lock': args.lock,
                        'pin': {k: sorted(v) for k, v in self.ctx.pins.items()}},
            'started': started, 'finished': now(),
            'noise': {'probes': self.probe.readings, 'before': self.probe.readings[0],
                      'after': self.probe.readings[-1]},
            'results': results,
        }
        if self.built.get('five_corpus'):
            document['five'] = {'corpus': self.built['five_corpus']}
        document['configurations'] = {}
        for runner in self.main + self.extra:
            document['configurations'][runner.label] = {
                'config': runner.config, 'available': not runner.unavailable(), 'pin': runner.pin,
                'startup_note': runner.startup_note, 'indicative': runner.indicative}
            if not runner.unavailable():
                document['comparators'].update(runner.versions())
        if self.rootfs:
            document['rootfs'] = json.loads((self.rootfs / 'bench/manifest.json').read_text())
        return document


def now():
    return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())


def tools_metadata(args):
    """Where each downloaded comparator came from and its SHA-256 (rootfs.py fetches them)."""
    tools = {}
    if args.matrix != 'gate' and args.runsc and os.path.exists(args.runsc):
        tools['runsc'] = {'path': str(args.runsc), 'sha256': sha256(args.runsc)}
        manifest = Path(args.runsc).with_name('runsc.json')
        if manifest.exists():
            tools['runsc'].update(json.loads(manifest.read_text()))
    for name in ('qemu', 'firecracker', 'kernel'):
        value = getattr(args, name, None)
        path = shutil.which(value) if value else None
        if path and args.matrix != 'gate':
            tools[name] = {'path': path, 'sha256': sha256(path)}
    return tools


# ---------------------------------------------------------------------------------------------
# Report


def fmt_value(value, unit):
    if value is None:
        return ''
    if value >= 100:
        return f'{value:,.0f} {unit}'
    return f'{value:.3g} {unit}'


def cell(record):
    if record is None:
        return ''
    if record['result'] == 'SKIP':
        detail = record.get('detail', '')
        if detail.startswith('not possible'):
            return 'not possible'
        return 'n/a' if detail.startswith('n/a') else 'skip'
    if record['result'] == 'FAIL':
        return 'FAIL'
    r, p = record.get('ratio_to_native'), record.get('ratio_p95')
    if r is None:
        return fmt_value(record['median'], '')
    text = f'{r:.2f}×'
    if p is not None:
        text += f' <sub>p95 {p:.2f}</sub>'
    if record.get('noisy'):
        text = f'*{text}*'
    return text


def report(document):
    results = document['results']
    by_case = {}
    for record in results:
        by_case.setdefault(record['case'], {})[record['label']] = record
    labels = []
    for record in results:
        if record['label'] not in labels:
            labels.append(record['label'])
    main = [label for label in labels if label != 'native' and not label.startswith('vmia-wine')
            and '-x86-64-' not in label]
    sweep = [label for label in labels if '-x86-64-' in label]
    wine = [label for label in labels if label.startswith('vmia-wine')]
    host, build_info, options = document['host'], document['build'], document['options']
    lines = [f'# vmia performance: {build_info["commit"][:12]}', '']
    lines += ['Generated by `tests/perf/bench.py report` from `results.json` (schema '
              f'`{document["schema"]}`). Ratios are *comparator / native* for the same case in the same run '
              '(higher is slower; throughput cases are inverted so that higher is still slower). Cells are the '
              'median ratio with the p95 ratio in small print (p95 is nearest rank: with 10 samples, the largest '
              'but one). *Italic* cells are noisy: coefficient of variation above 5% (CPU, system call, process, '
              'memory) or 10% (startup, I/O, network, real workloads), or a native noise probe drifted more than 5% '
              'while the case ran.', '']
    lines += ['## Run', '',
              '| | |', '| --- | --- |',
              f'| Host | {host["os"]}, kernel {host["kernel"]}, {host["virtualization"]} (hypervisor bit '
              f'{"set" if host["hypervisor_bit"] else "clear"}) |',
              f'| CPU | {host["cpu"]}, {host["cpus"]} CPUs, x86-64-{host["x86_64_level"]}; PMU '
              f'{"available" if host["pmu"] else "not exposed"}, frequency control '
              f'{"available" if host["cpufreq"] else "none"} |',
              f'| Memory | {host["memory_kib"] // 1024} MiB |',
              f'| Build | `{build_info["commit"]}`{" (dirty tree)" if build_info["dirty"] else ""}, worker SHA-256 '
              f'`{build_info["worker_sha256"][:16]}…`, zig {build_info["zig"]}, {build_info["cc"]} |',
              f'| Comparators | {", ".join(f"{k} {v}" for k, v in sorted(document["comparators"].items()))} |',
              f'| Options | {options["repeat"]} repetitions after {options["warmup"]} warmup, interleaved; '
              f'micro budget {options["budget_ms"]} ms; pinned: single-threaded cases to CPU '
              f'{options["pin"]["single"]}, two-party cases to {options["pin"]["pair"]}, `-j4` and gVisor to '
              f'{options["pin"]["all"]} |',
              f'| Load | before {document["noise"]["before"]["loadavg"]}, after '
              f'{document["noise"]["after"]["loadavg"]} |',
              f'| Time | {document["started"]} to {document["finished"]} |', '']
    tools = document.get('tools', {})
    if tools or document.get('rootfs'):
        lines += ['Downloads (cached outside the repository; SHA-256 in `results.json`): ' + ', '.join(
            [f'{name} `{info["sha256"][:16]}…`' for name, info in sorted(tools.items())] +
            ([f'Alpine {document["rootfs"]["alpine"]} rootfs with {len(document["rootfs"]["packages"])} packages']
             if document.get('rootfs') else [])) + '.', '']
    notes = {}
    for group in (*workloads.GROUPS, 'five'):
        cases = [case for case in workloads.CASES + workloads.FIVE if case.group == group and case.name in by_case]
        if not cases:
            continue
        columns = main
        lines += [f'## {group}', '', '| case | native | ' + ' | '.join(columns) + ' |',
                  '| --- | --- | ' + ' | '.join('---' for _ in columns) + ' |']
        for case in cases:
            row = by_case[case.name]
            native = row.get('native')
            native_text = fmt_value(native.get('median'), case.unit) if native and native['result'] == 'PASS' else (
                cell(native) if native else '')
            cells = []
            for label in columns:
                record = row.get(label)
                cells.append(cell(record))
                if record and record['result'] != 'PASS':
                    notes[(label, record.get('detail', ''))] = notes.get((label, record.get('detail', '')), []) + [
                        case.name]
            lines.append(f'| `{case.name}` | {native_text} | ' + ' | '.join(cells) + ' |')
        lines.append('')
        if group == 'start':
            for label in main:
                note = document['configurations'].get(label, {}).get('startup_note')
                if note:
                    lines.append(f'- `{label}`: {note}.')
            lines.append('- Startup is the time from spawn to the first byte of output; the time to exit is in '
                         '`results.json` (`extra.exit_ms`).')
            lines.append('')
        if group == 'five':
            # The same runs from spawn to exit: startup (Node, compiling the modules) and teardown in.
            lines += ['Same source, five ways: above, the timed pass inside the program (after a warm-up pass); '
                      'below, the same runs from spawn to exit.', '',
                      '| case | native | ' + ' | '.join(columns) + ' |',
                      '| --- | --- | ' + ' | '.join('---' for _ in columns) + ' |']
            for case in cases:
                row = by_case[case.name]
                native = row.get('native') or {}
                exits = []
                for label in columns:
                    record = row.get(label)
                    value = record.get('exit_ratio_to_native') if record else None
                    exits.append(f'{value:.2f}×' if value else cell(record))
                lines.append(f'| `{case.name}` | {fmt_value(native.get("extra", {}).get("exit_ms"), "ms")} | ' +
                             ' | '.join(exits) + ' |')
            lines.append('')
            for label in main:
                note = document['configurations'].get(label, {}).get('startup_note')
                if note:
                    lines.append(f'- `{label}`: from spawn to exit {note}.')
            lines.append('')
    if notes:
        lines += ['## Not run', '']
        for (label, detail), names in sorted(notes.items()):
            lines.append(f'- `{label}` on {", ".join(f"`{n}`" for n in names)}: {detail}')
        lines.append('')
    stats_rows = [r for r in results if r.get('engine_stats') and 'error' not in r['engine_stats']
                  and r['label'] == 'vmia-shadow']
    if stats_rows:
        keys = ('blocks', 'lookups', 'indirect_misses', 'watch_faults',
                'invalidations', 'shadow_bytes', 'metadata_bytes')
        lines += ['## Engine statistics', '',
                  'From one unmeasured run per vmia configuration with `--debug shadow-stats` (the line of the '
                  'process that exited last).', '',
                  '| case | config | ' + ' | '.join(keys) + ' |', '| --- | --- | ' + ' | '.join('---' for _ in keys) + ' |']
        for record in stats_rows:
            s = record['engine_stats']
            lines.append(f'| `{record["case"]}` | {record["label"]} | ' + ' | '.join(
                f'{s.get(k, 0):,}' for k in keys) + ' |')
        lines.append('')
    count_rows = [r for r in results if r.get('host_counts') and 'error' not in r['host_counts']]
    if count_rows:
        engine_keys = ('blocks', 'invalidations', 'watch_faults', 'watch_replays', 'watch_bursts', 'shared_drops',
                       'object_drops')
        host_keys = tuple(HOST_COUNTS.values())
        lines += ['## Host counts', '',
                  'From one unmeasured run per configuration under `perf stat` (the whole process tree; '
                  '`host_signals` counts every signal delivered, write watches included), with the engine '
                  'statistics of the vmia configurations beside them.', '',
                  '| case | config | ' + ' | '.join(host_keys + engine_keys) + ' |',
                  '| --- | --- | ' + ' | '.join('---' for _ in host_keys + engine_keys) + ' |']
        for record in count_rows:
            counts, stats = record['host_counts'], record.get('engine_stats') or {}
            cells = [f'{counts.get(k, 0):,}' for k in host_keys]
            cells += [f'{stats[k]:,}' if k in stats else '' for k in engine_keys]
            lines.append(f'| `{record["case"]}` | {record["label"]} | ' + ' | '.join(cells) + ' |')
        lines.append('')
    if sweep:
        lines += ['## CPU baselines', '',
                  'Same ratios, for the configurations only startup and CPU-bound cases are crossed with.', '',
                  '| case | ' + ' | '.join(sweep) + ' |', '| --- | ' + ' | '.join('---' for _ in sweep) + ' |']
        for case in workloads.CASES:
            row = by_case.get(case.name, {})
            if any(label in row for label in sweep):
                lines.append(f'| `{case.name}` | ' + ' | '.join(cell(row.get(label)) for label in sweep) + ' |')
        lines.append('')
    if wine:
        lines += ['## Windows x64 worker under wine (indicative only)', '',
                  'Wine is Win32 on top of Linux: a system call here is several translations deep and process '
                  'creation is not Windows\'. These numbers catch large regressions in the Windows worker and are '
                  'not compared with the other comparators.', '',
                  '| case | ' + ' | '.join(wine) + ' |', '| --- | ' + ' | '.join('---' for _ in wine) + ' |']
        for case in workloads.CASES:
            row = by_case.get(case.name, {})
            if any(label in row for label in wine):
                cells = []
                for label in wine:
                    record = row.get(label)
                    cells.append(fmt_value(record['median'], case.unit) if record and record['result'] == 'PASS'
                                 else cell(record))
                lines.append(f'| `{case.name}` | ' + ' | '.join(cells) + ' |')
        lines.append('')
    probes = document['noise'].get('probes', [])
    if probes:
        spins = [p['probe.spin'] for p in probes if p.get('probe.spin')]
        calls = [p['sys.getpid'] for p in probes if p.get('sys.getpid')]
        loads = [p['loadavg'][0] for p in probes]
        lines += ['## Noise', '',
                  f'{len(probes)} native probes. Spin loop {min(spins):.3g}–{max(spins):.3g} ns/op, getpid '
                  f'{min(calls):.3g}–{max(calls):.3g} ns/op, 1-minute load average {min(loads):.1f}–{max(loads):.1f}. '
                  f'{sum(1 for r in results if r.get("noisy"))} of '
                  f'{sum(1 for r in results if r["result"] == "PASS")} results are marked noisy. This VM has no '
                  'isolated CPUs and no frequency control: pinning reduces migration noise but cannot remove other '
                  'tenants.', '']
    return '\n'.join(lines)


# ---------------------------------------------------------------------------------------------
# Gate


def gate_compare(baseline, records):
    """Compares a gate run with the baseline: (failures, warnings, improvements), each a list of
    text, and the cases that failed."""
    expected = {(r['case'], r['label']): r for r in baseline['results'] if r['result'] == 'PASS'}
    failures, warnings, improved, failing = [], [], [], set()
    for record in records:
        key = (record['case'], record['label'])
        if record['label'] == 'native' or key not in expected:
            continue
        if record['result'] != 'PASS':
            failures.append(f'{key[0]} {key[1]}: {record["result"]} {record.get("detail", "")}')
            failing.add(key[0])
            continue
        case = workloads.BY_NAME[key[0]]
        base, now_ratio = expected[key]['ratio_to_native'], record['ratio_to_native']
        factor = now_ratio / base
        # What the baseline ratio predicts for this run's native number, in the case's unit.
        native = record['native_median']
        predicted = native * base if case.better == 'lower' else native / base
        text = f'{key[0]} {key[1]}: ratio {now_ratio:.2f}, baseline {base:.2f} (x{factor:.2f})'
        if factor > GATE_FAIL and abs(record['median'] - predicted) > workloads.GATE[key[0]]:
            failures.append(f'{text}, above {GATE_FAIL}x the baseline ratio')
            failing.add(key[0])
        elif factor > GATE_WARN:
            warnings.append(text)
        elif factor < GATE_IMPROVED:
            improved.append(text)
    for text, cases in gate_scaling(records):
        failures.append(text)
        failing.update(cases)
    return failures, warnings, improved, failing


def gate_scaling(records):
    """The gate's cases that run on several threads against their single-threaded reference
    (workloads.GATE_SCALING): a list of (text, the two cases) for each that does not scale."""
    passed = {(r['case'], r['label']): r for r in records if r['result'] == 'PASS'}
    found = []
    for case, (reference, wanted) in workloads.GATE_SCALING.items():
        for (name, label), threads in sorted(passed.items()):
            single = passed.get((reference, label))
            if name != case or label == 'native' or not single:
                continue
            native = single['native_median'] / threads['native_median']
            speedup = single['median'] / threads['median']
            needed = min(wanted, native) / GATE_WARN
            if speedup < needed:
                found.append((f'{case} {label}: {speedup:.2f}x as fast per entry as {reference}, needs '
                              f'{needed:.2f}x (native {native:.2f}x)', {case, reference}))
    return found


def gate(args):
    out = Path(args.out).resolve()
    args.matrix = 'gate'
    args.rootfs = None
    started = now()
    session = Session(args, out, gate=True)
    results = session.run([workloads.BY_NAME[name] for name in workloads.GATE])
    if args.update:
        BASELINE.parent.mkdir(exist_ok=True)
        BASELINE.write_text(json.dumps(session.document(results, started), indent=1) + '\n')
        print(f'gate: wrote {BASELINE}')
        return 0
    baseline = json.loads(BASELINE.read_text())
    failures, warnings, improved, failing = gate_compare(baseline, results)
    if failing:
        # One retry of each failing case before it fails (README, "Regression gate").
        print(f'gate: retrying {", ".join(sorted(failing))}', flush=True)
        again = session.run([workloads.BY_NAME[name] for name in sorted(failing)])
        results = [r for r in results if r['case'] not in failing] + again
        failures, warnings, improved, _ = gate_compare(baseline, results)
    (out / 'gate.json').write_text(json.dumps(session.document(results, started), indent=1) + '\n')
    for text in warnings:
        print(f'gate: warning: {text}, above {GATE_WARN}x the baseline ratio')
    for text in improved:
        print(f'gate: improved: {text}; take it in with bench.py gate --update')
    for text in failures:
        print(f'gate: FAIL: {text}, after a retry')
    print(f'gate: {len(results)} results, {len(failures)} failures, {len(warnings)} warnings; '
          f'load average {load()["loadavg"]}')
    return 1 if failures else 0


# ---------------------------------------------------------------------------------------------


def comparator_options(parser):
    parser.add_argument('--out', required=True)
    parser.add_argument('--repeat', type=int)
    parser.add_argument('--warmup', type=int, default=1)
    parser.add_argument('--budget-ms', type=int)
    parser.add_argument('--pin', type=int, default=2, help='index of the CPU single-threaded cases run on')
    parser.add_argument('--lock', help='a file to flock around each single run (not the whole run)')
    parser.add_argument('--wine', default='wine')
    parser.add_argument('--wineprefix', default=os.environ.get('WINEPREFIX', str(Path.home() / '.wine')))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('list')
    run = commands.add_parser('run')
    comparator_options(run)
    run.add_argument('--matrix', choices=('full', 'main', 'ci', 'five'), default='full',
                     help='full: README.md\'s matrix; main: native, vmia, runsc, qemu only; ci: native and '
                          'vmia, and the cases of workloads.CI unless --cases names others; five: same source, '
                          'five ways (workloads.FIVE; Node from --wasm-node, default node)')
    run.add_argument('--cases', nargs='*')
    run.add_argument('--rootless', action='store_true',
                     help='without root: native runs the run\'s own programs in place (no chroot); the '
                          'benchmark rootfs\'s cases are skipped')
    run.add_argument('--wasm-node', metavar='NODE',
                     help='also run vmia.wasm in this Node (configuration vmia-wasm; x86-64 hosts)')
    run.add_argument('--rootfs', default=str(DEFAULT_CACHE / 'rootfs'))
    run.add_argument('--runsc', default=str(DEFAULT_CACHE / 'tools/runsc'))
    run.add_argument('--qemu', default='qemu-x86_64')
    run.add_argument('--firecracker')
    run.add_argument('--kernel')
    run.add_argument('--perf-record', nargs='*', metavar='LABEL',
                     help='also sample one run of these configurations (e.g. vmia-shadow) with perf')
    run.add_argument('--worker', action='append', metavar='LABEL=PATH',
                     help='also run this build of the Linux worker, as configuration vmia-LABEL')
    run.add_argument('--wine-worker', action='append', metavar='LABEL=PATH',
                     help='also run this build of the Windows worker (engine-test) under wine, as '
                          'vmia-wine-LABEL, on the cases of the wine sweep')
    run.add_argument('--configs', nargs='*', metavar='LABEL',
                     help='run only these configurations (and native)')
    rep = commands.add_parser('report')
    rep.add_argument('results')
    rep.add_argument('--out')
    gate_parser = commands.add_parser('gate')
    comparator_options(gate_parser)
    gate_parser.add_argument('--update', action='store_true', help='rewrite the baseline from this run')
    args = parser.parse_args()

    if args.command == 'list':
        for case in workloads.CASES + workloads.FIVE:
            na = '; '.join(f'{k}: {v}' for k, v in case.na.items())
            print(f'{case.name:24} {case.root:7} {case.timing:7} {case.unit:16} {na}')
        return 0
    # A terminated run still unmounts the roots' /proc (RootDevices) and closes runners.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    if args.command == 'report':
        text = report(json.loads(Path(args.results).read_text()))
        if args.out:
            Path(args.out).write_text(text + '\n')
        else:
            print(text)
        return 0
    if platform.system() != 'Linux' or ARCH not in ('x86_64', 'aarch64'):
        raise SystemExit('bench: needs an x86-64 or AArch64 Linux host')
    if ARCH != 'x86_64' and (args.command == 'gate' or args.matrix not in ('ci', 'five')):
        raise SystemExit('bench: on AArch64 only `run --matrix ci` and `run --matrix five`')
    if args.command == 'run' and args.matrix == 'five':
        args.wasm_node = args.wasm_node or 'node'
    elif getattr(args, 'wasm_node', None) and ARCH != 'x86_64':
        raise SystemExit('bench: --wasm-node needs an x86-64 host (vmia.wasm runs x86-64 guests)')
    if os.geteuid() != 0 and not getattr(args, 'rootless', False):
        raise SystemExit('bench: needs root (the native comparator chroots into the roots), or run --rootless')
    if args.command == 'gate':
        args.repeat = args.repeat or 5
        args.budget_ms = args.budget_ms or 100
        return gate(args)
    args.repeat = args.repeat or 10
    args.budget_ms = args.budget_ms or 200
    out = Path(args.out).resolve()
    started = now()
    session = Session(args, out)
    try:
        if args.matrix == 'five':
            names = args.cases or [case.name for case in workloads.FIVE]
            unknown = [name for name in names if not name.startswith('five.') or name not in workloads.BY_NAME]
            if unknown:
                raise SystemExit(f'bench: not a case of the five set: {", ".join(unknown)}')
            results = session.run([workloads.BY_NAME[name] for name in names])
        else:
            cases = args.cases or (list(workloads.CI) if args.matrix == 'ci' else ['all'])
            results = session.run(workloads.select(cases))
    finally:
        session.close()
    document = session.document(results, started)
    (out / 'results.json').write_text(json.dumps(document, indent=1) + '\n')
    print(f'bench: wrote {out / "results.json"}', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
