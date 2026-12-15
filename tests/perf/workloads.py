"""The cases of tests/perf/bench.py: one declarative entry per case (README.md, "Cases").

A case says which program it runs (with guest paths, in one of the roots runners.py describes),
how its number is taken, in what unit, and which comparator families cannot run it and why.
Paths under /bench/run are the run's own programs (bench.py builds them); /bench/work is the
writable work directory of the bench and alpine roots; HOST_RUN stands for the run's directory of
programs linked against the host's C library, which run in the host root.
"""

from dataclasses import dataclass, field

RUN = '/bench/run'
WORK = '/bench/work'
HOST_RUN = '{host_run}'  # replaced by bench.py with OUT/host

# How a case's number is taken:
#   self    the guest program times itself; `key` is the first word of its output line and `column`
#           the index of the number on it
#   start   time from spawn to the first byte of output (primary) and to exit
#   wall    wall time to exit, with the children's user+system time
#   memory  the program prints "ready" once its processes are up; their memory is then summed
#           over the host process tree (memory.py) and divided by `processes`
TIMING = ('self', 'start', 'wall', 'memory')

QEMU_NO_EXEC = 'n/a: QEMU user mode does not follow execve (the new program would run natively)'


@dataclass
class Case:
    name: str
    root: str               # 'bench', 'alpine', 'host', 'overlay' or 'image'
    argv: list
    timing: str
    unit: str
    better: str = 'lower'
    key: str = None         # self: first word of the output line
    column: int = 1         # self: index of the number on it
    throughput: bool = False  # self: the number is ns per MiB, reported as MB/s
    pin: str = 'single'     # 'single', 'pair' or 'all' (bench.py maps these to CPUs)
    processes: int = 1      # memory: guest processes the total is divided by
    instances: int = 1      # memory: separate copies of the command started together
    timeout: int = 120
    repeat: int = None      # at most this many repetitions (the long real workloads)
    na: dict = field(default_factory=dict)  # comparator family -> reason it is n/a
    # The comparator configurations beyond the main ones (bench.py: SWEEP_GROUPS); a case is in
    # the wine and CPU-baseline sweeps when its group is.
    wine: bool = False
    # The unmeasured statistics run also counts the host's mprotect calls, signals and page faults
    # of the whole process tree (bench.py, host_counts): what a write watch costs the host.
    host_counts: bool = False
    # Environment the case's program runs with, on top of the runner's (every comparator gets it;
    # the ones it does not concern ignore it).
    env: dict = field(default_factory=dict)
    # Debugging switches of vmia's the case runs with (vmia run --debug); the other comparators
    # have none.
    debug: tuple = ()
    # self: the index of a word on the output line that every comparator must print alike (a
    # checksum of the result; bench.py fails a comparator whose word differs from native's).
    check: int = None
    # self: also record the time from spawn to exit (extra.exit_ms), startup and teardown included.
    exit_time: bool = False

    @property
    def group(self):
        return self.name.split('.', 1)[0]

    @property
    def noise_limit(self):
        """Coefficient of variation above which a result is marked noisy (README, "Noise")."""
        return 0.05 if self.group in ('cpu', 'sys', 'proc', 'mem', 'five') else 0.10


def micro(name, pin='single', unit='ns/op', na=None, wine=False, throughput=False):
    """A case of micro.c; its budget is the run's (bench.py fills in {budget})."""
    if throughput:
        unit = 'MB/s'
    return Case(name, 'bench', [f'{RUN}/micro', '-b', '{budget}', '-d', WORK, '-x', f'{RUN}/hello', name], 'self',
                unit, 'higher' if throughput else 'lower', key=name, column=1, throughput=throughput, pin=pin,
                na=na or {}, wine=wine)


def jit(name, phase, pin='single'):
    """A case of jit.c: its steady state (phase '') or its first operations ('-warmup')."""
    return Case(f'jit.{name}{phase}', 'bench', [f'{RUN}/jit', '-b', '{budget}', f'jit.{name}'], 'self', 'ns/op',
                key=f'jit.{name}{phase}', column=1, pin=pin, wine=True, host_counts=True)


def mt(name, threads=4, debug=()):
    """A case of mt.c with THREADS threads; one thread runs the program's `name` as the reference."""
    suffix = '' if threads == 4 else f'-{threads}t'
    program = name.split('-')[0]
    return Case(f'{name}{suffix}', 'bench', [f'{RUN}/mt', '-b', '{budget}', '-t', str(threads), program], 'self',
                'ns/op', key=name, column=1, pin='all', debug=debug)



def mtio(name, threads=4):
    """A case of mtio.c with THREADS threads (`-1t`: one, the reference mt.io's threads should stay near)."""
    suffix = '' if threads == 4 else f'-{threads}t'
    return Case(f'{name}{suffix}', 'bench', [f'{RUN}/mtio', '-b', '{budget}', '-t', str(threads), name], 'self',
                'ns/op', key=name, column=1, pin='all')

CASES = [
    # Startup
    Case('start.static', 'bench', [f'{RUN}/hello'], 'start', 'ms', wine=True),
    Case('start.static-pie', 'bench', [f'{RUN}/hello-pie'], 'start', 'ms'),
    Case('start.dynamic-musl', 'alpine', ['/bench/bin/hello-dynamic'], 'start', 'ms'),
    Case('start.dynamic-glibc', 'host', [f'{HOST_RUN}/hello-glibc'], 'start', 'ms'),
    Case('start.python', 'alpine', ['/usr/bin/python3', '-c', 'print("hello")'], 'start', 'ms'),
    # System calls
    micro('sys.getpid', wine=True),
    micro('sys.pipe-rw', wine=True),
    micro('sys.pipe-pingpong', pin='pair', wine=True),
    micro('sys.clock-gettime', wine=True),
    micro('sys.futex', pin='pair', wine=True),
    # Processes
    micro('proc.fork-exit-wait', wine=True),
    micro('proc.fork-exec', na={'qemu': QEMU_NO_EXEC}, wine=True),
    micro('proc.posix-spawn', na={'qemu': QEMU_NO_EXEC}, wine=True),
    micro('proc.thread', pin='pair'),
    # Memory
    micro('mem.mmap-munmap'),
    micro('mem.page-fault'),
    Case('mem.forks-static', 'bench', [f'{RUN}/forks', '16'], 'memory', 'KiB PSS/process', processes=17),
    Case('mem.forks-dynamic', 'host', [f'{HOST_RUN}/forks-dynamic', '16'], 'memory', 'KiB PSS/process',
         processes=17),
    Case('mem.python-instances', 'host',
         ['/usr/bin/python3', '-S', '-c', 'import sys; print("ready", flush=True); sys.stdin.read()'],
         'memory', 'KiB PSS/process', processes=4, instances=4),
    # Translator-bound CPU
    *[Case(f'cpu.{name}', 'bench', [f'{RUN}/calls', name, '1'], 'self', 'ms', key=name, column=-2, wine=True)
      for name in ('fib', 'dispatch', 'interp', 'unwind')],
    # Mechanism benchmarks (calls.c): each isolates one kind of branch the translator handles.
    *[Case(f'cpu.{name}', 'bench', [f'{RUN}/calls', name, '1'], 'self', 'ms', key=name, column=-2, wine=True)
      for name in ('ret-mono', 'ret-poly', 'ind-fixed', 'ind-rotate', 'jcc')],
    *[Case(f'cpu.{name}', 'host', ['/usr/bin/python3', '-S', f'{HOST_RUN}/pyloop.py'], 'self', 'ms', key=name,
           column=-2) for name in ('py-calls', 'py-dicts')],
    # I/O
    micro('io.write', throughput=True),
    micro('io.read', throughput=True),
    micro('io.small-files', unit='ns/file'),
    micro('io.walk', unit='ns/entry'),
    # Four threads walk the same tree at once: whether the lookups of one process serialize.
    micro('io.walk-mt', unit='ns/entry', pin='all'),
    # The same walk with an overlay as the root: path resolution through its layers.
    Case('io.walk-overlay', 'overlay', [f'{RUN}/micro', '-b', '{budget}', '-d', WORK, '-x', f'{RUN}/hello', 'io.walk'],
         'self', 'ns/entry', key='io.walk'),
    # The same walk of a tree that is part of an immutable root: its names and stats from memory.
    Case('io.walk-image', 'image', [f'{RUN}/micro', '-b', '{budget}', '-d', WORK, '-x', f'{RUN}/hello', 'io.walk-image'],
         'self', 'ns/entry', key='io.walk-image'),
    # Four threads walk at once in each of those roots: whether the overlay's and the index's lookups
    # of one process serialize.
    Case('io.walk-mt-overlay', 'overlay',
         [f'{RUN}/micro', '-b', '{budget}', '-d', WORK, '-x', f'{RUN}/hello', 'io.walk-mt'], 'self', 'ns/entry',
         key='io.walk-mt', pin='all'),
    Case('io.walk-mt-image', 'image',
         [f'{RUN}/micro', '-b', '{budget}', '-d', WORK, '-x', f'{RUN}/hello', 'io.walk-mt-image'], 'self',
         'ns/entry', key='io.walk-mt-image', pin='all'),
    # Network
    micro('net.tcp-connect', pin='pair'),
    micro('net.tcp-latency', pin='pair'),
    micro('net.tcp-throughput', pin='pair', throughput=True),
    # Real workloads in the benchmark rootfs
    # A configuration that exceeds a case's timeout FAILs it with that reason and is not repeated.
    # The compile cases take 7 s natively; under the worker a single cc1 run of one Lua file takes
    # about a minute (results/ explains why), so they get fewer repetitions and a timeout that
    # keeps a full run within hours.
    Case('app.compile', 'alpine', ['/bin/sh', '/bench/app.sh', 'compile', '{work}'], 'wall', 'ms', timeout=300,
         repeat=3, na={'qemu': QEMU_NO_EXEC}),
    Case('app.compile-j4', 'alpine', ['/bin/sh', '/bench/app.sh', 'compile-j4', '{work}'], 'wall', 'ms',
         pin='all', timeout=300, repeat=3, na={'qemu': QEMU_NO_EXEC}),
    Case('app.git', 'alpine', ['/bin/sh', '/bench/app.sh', 'git', '{work}'], 'wall', 'ms', timeout=300,
         repeat=5, na={'qemu': QEMU_NO_EXEC}),
    Case('app.sqlite', 'alpine', ['/bench/bin/speedtest1', '--size', '25', '{work}/db.sqlite'], 'wall', 'ms',
         timeout=300, repeat=5),
    Case('app.python', 'alpine', ['/usr/bin/python3', '/bench/pyloop.py'], 'wall', 'ms', timeout=300),
    Case('app.node', 'alpine', ['/usr/bin/node', '/bench/node_loop.js'], 'wall', 'ms', timeout=300, repeat=5),
    # Code written at run time (README, "JIT"): each program times its first operations from fresh
    # code memory (the warm-up, CASE-warmup) apart from the steady state after them (CASE).
    *[jit(name, phase, pin='pair' if name == 'patch-mt' else 'single')
      for name in ('patch', 'patch-mt', 'emit', 'dual') for phase in ('-warmup', '')],
    *[Case(f'jit.node{phase}', 'alpine', ['/usr/bin/node', '/bench/node_jit.js'], 'self', 'ms',
           key=f'node-jit{phase}', column=1, timeout=300, repeat=5, host_counts=True) for phase in ('-warmup', '')],
    *[Case(f'jit.java{phase}', 'host', ['/usr/bin/java', '-cp', HOST_RUN, 'Jit'], 'self', 'ms',
           key=f'java-jit{phase}', column=1, timeout=300, repeat=5, host_counts=True) for phase in ('-warmup', '')],
    *[Case(f'jit.wasm{phase}', 'alpine', ['/usr/bin/node', '/bench/node_wasm.js'], 'self', 'ms',
           key=f'wasm-jit{phase}', column=1, timeout=300, repeat=5, host_counts=True) for phase in ('-warmup', '')],
    # PHP's tracing JIT; file_update_protection=0 lets OPcache cache (and so the JIT compile) the
    # files the script has just written.
    *[Case(f'jit.php{phase}', 'host',
           ['/usr/bin/php', '-d', 'opcache.enable_cli=1', '-d', 'opcache.jit=tracing', '-d', 'opcache.jit_buffer_size=64M',
            '-d', 'opcache.file_update_protection=0', f'{HOST_RUN}/php_jit.php'], 'self', 'ms',
           key=f'php-jit{phase}', column=1, timeout=300, repeat=5, host_counts=True) for phase in ('-warmup', '')],
]

# Threads of one process that need the translator at once (README, "Threads"): mt.c, then real
# programs whose threads do.
CASES += [
    mt('mt.cold-first'), mt('mt.cold'), mt('mt.cold-first', 1), mt('mt.cold', 1),
    mt('mt.poly-warmup'), mt('mt.poly'), mt('mt.poly-warmup', 1), mt('mt.poly', 1),
    # A few small code banks, so that the translator's code space fills and is reused meanwhile.
    *[mt(name, debug=('shadow-banks=4:1048576',)) for name in ('mt.recycle', 'mt.recycle-emit')],
    # Descriptor I/O of threads of one process (mtio.c): whether the runtime runs it in parallel.
    *[mtio(name, threads) for name in ('mt.io', 'mt.io-file', 'mt.io-blocked', 'mt.io-pingpong') for threads in (4, 1)
      if threads == 4 or name in ('mt.io', 'mt.io-file')],
    *[Case(f'mt.java{phase}', 'host', ['/usr/bin/java', '-cp', HOST_RUN, 'Mt'], 'self', 'ms',
           key=f'java-mt{phase}', column=1, pin='all', timeout=300, repeat=3) for phase in ('-warmup', '')],
    *[Case(f'mt.node{phase}', 'alpine', ['/usr/bin/node', '/bench/node_mt.js'], 'self', 'ms',
           key=f'node-mt{phase}', column=1, pin='all', timeout=300, repeat=3) for phase in ('-warmup', '')],
    # JavaScriptCore's shell (Debian/Ubuntu: libjavascriptcoregtk-bin), threads by test262 agents.
    *[Case(f'mt.jsc{phase}', 'host', ['/usr/bin/jsc', f'{HOST_RUN}/jsc_mt.js'], 'self', 'ms',
           key=f'jsc-mt{phase}', column=1, pin='all', timeout=300, repeat=3) for phase in ('-warmup', '')],
]

BY_NAME = {case.name: case for case in CASES}
GROUPS = ('start', 'sys', 'proc', 'mem', 'cpu', 'io', 'net', 'app', 'jit', 'mt')

# The CPU-baseline sweep covers the groups the baseline can change (README, "Matrix").
SWEEP_GROUPS = ('start', 'cpu')

# The regression gate (README, "Regression gate"): native and vmia only, a fixed subset. Each
# entry is the case and the smallest absolute difference (in the case's unit) that can fail it,
# so that a cheap case cannot fail on a wobble of a few nanoseconds.
GATE = {
    'start.static': 2.5,
    'sys.getpid': 50.0,
    'sys.pipe-rw': 100.0,
    'proc.fork-exit-wait': 20000.0,
    'mem.page-fault': 200.0,
    'cpu.fib': 5.0,
    'cpu.dispatch': 10.0,
    'mem.forks-static': 64.0,
    'io.walk': 400.0,
    'io.walk-mt': 400.0,
}

# The performance matrix's set (bench.py run --matrix ci; README.md, "The performance matrix"):
# a few cases of each kind that need no benchmark rootfs and no root, which a series runs every
# night in a few minutes. Ratios to native of these are what the matrix keeps.
CI = ('start.static', 'sys.getpid', 'sys.pipe-rw', 'proc.fork-exit-wait', 'proc.fork-exec', 'mem.page-fault',
      'cpu.fib', 'cpu.dispatch', 'cpu.interp', 'cpu.jcc', 'io.small-files', 'net.tcp-latency')

# "Same source, five ways" (bench.py run --matrix five; README.md, "Same source, five ways";
# refactor/55-perf-matrix.md, section 8): five.c built per workload for the host (native, and the
# static ELF vmia-shadow and vmia-wasm run), for vmia's native wasm32 channel (vmia-wasm32) and for
# plain WASI (wasi-node, wasmtime). Not in CASES: no other set builds these programs.
FIVE_WORKLOADS = {
    'fib': 'calls.c fib: recursive calls',
    'dispatch': 'calls.c dispatch: indirect calls',
    'interp': 'calls.c interp: a bytecode interpreter',
    'jcc': 'calls.c jcc: conditional branches',
    'zstd': 'Zstandard decoder: decompress 0.9 MB 160 times',
    'zstd-fork': 'the same over 4 children of fork(), output piped back',
}
NO_FORK = 'not possible: WASI has no fork'
FIVE = [Case(f'five.{name}', 'bench', [f'{RUN}/five-{name}'], 'self', 'ms', key=name, column=2, check=1,
             exit_time=True, na={'wasi': NO_FORK} if name == 'zstd-fork' else {})
        for name in FIVE_WORKLOADS]
BY_NAME.update({case.name: case for case in FIVE})

# What the gate holds a case of it to beside its baseline: CASE: (REFERENCE, SPEEDUP), where CASE
# does REFERENCE's work on several threads of one process at once and its number is per unit of
# that work. Their speedup under vmia (REFERENCE's number over CASE's) must reach SPEEDUP, or the
# native one where the host itself falls short of SPEEDUP (a host kernel that serializes the work
# cannot show more), less the gate's warning margin for noise (README, "Regression gate").
GATE_SCALING = {
    # Path calls of one process run beside each other (refactor/29-host-files.md, 7.2a): four
    # walkers take at most half the time per entry of one.
    'io.walk-mt': ('io.walk', 2.0),
}


def select(patterns):
    """The cases whose names match one of PATTERNS: a full name, a group ('sys'), or 'all'."""
    if not patterns or 'all' in patterns:
        return list(CASES)
    chosen = []
    for case in CASES:
        if case.name in patterns or case.group in patterns:
            chosen.append(case)
    unknown = [p for p in patterns if p not in BY_NAME and p not in GROUPS]
    if unknown:
        raise SystemExit(f'bench: unknown case or group: {", ".join(unknown)}')
    return chosen
