"""How to launch a guest ELF on each backend: the one place that knows how to run a guest on each host.

suite.py's own cases use the launch helpers (clean_environment, run, CrossOver, runtime_launcher,
macos_program, run_options, MacosInstance);
the external suites (tests/external/matrix.py) use the Backend classes, one per matrix backend:

  linux-native   the ELF itself, on the host kernel: the oracle
  linux-worker   the linux-x86_64-worker target of runtime/sources.txt (vmia run --cpu),
                 as tests/linux/run.sh runs it
  windows-wine   the engine-test build of tools/build_windows.sh under wine (--engine, --cpu), as
                 runtime/tools/wine_smoke.sh runs it

shadow is the one engine either worker has; the cell names it so that another can join.

A matrix cell is <arch>-<backend>[-<engine>][@<cpu>] (tests/external/README.md, section 4).
"""

from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import platform
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import uuid

if os.name == 'nt':
    import msvcrt
else:
    import fcntl


def lock_exclusive(file):
    """Waits for an exclusive lock on the open file `file`, held until it is closed: flock on POSIX
    hosts, a lock of its first byte on Windows (which has no fcntl), retried as long as it takes."""
    if os.name != 'nt':
        fcntl.flock(file, fcntl.LOCK_EX)
        return
    file.seek(0)
    while True:
        try:
            msvcrt.locking(file.fileno(), msvcrt.LK_LOCK, 1)  # retries for about ten seconds
            return
        except OSError:
            continue

REPOSITORY = Path(__file__).resolve().parents[2]
RUNTIME = REPOSITORY / 'runtime'
sys.path.insert(0, str(REPOSITORY / 'tests/flaky'))
import state as state_report  # noqa: E402
MACHINE_ALIASES = {'arm64': 'aarch64', 'amd64': 'x86_64'}
HOST_ARCH = MACHINE_ALIASES.get(platform.machine(), platform.machine())
CPU_BASELINES = ('host', 'x86-64-v1', 'x86-64-v2', 'x86-64-v3', 'x86-64-v4')
UNPRIVILEGED = 65534       # nobody: what root runs the guests as


# Launch helpers for suite.py's hand-written cases -------------------------------------------------

@dataclass(frozen=True)
class HostMount:
    """The value of -v: a host directory at a guest path. The directory is named as the launcher's
    host names it, which under CrossOver is not as this process does (CrossOver.command)."""
    host: Path
    guest: str

    def __str__(self):
        return f'{self.host}:{self.guest}'


@dataclass(frozen=True)
class CrossOver:
    wine: Path
    bottle: str
    executable: Path

    def command(self, arguments):
        # Wine's default argument quoting loses trailing backslashes. Let Python
        # encode the Windows command line and leave guest POSIX paths untouched.
        def windows(path):
            return 'Z:' + str(path).replace('/', '\\')
        windows_arguments = [windows(arg) if isinstance(arg, Path)
                             else f'{windows(arg.host)}:{arg.guest}' if isinstance(arg, HostMount) else arg
                             for arg in arguments]
        return [self.wine, '--bottle', self.bottle, '--no-quotes', self.executable,
                subprocess.list2cmdline(windows_arguments)]


def windows_run(launcher, program, options=(), root=None):
    """The words of `vmia run` on a Windows host for the host ELF `program`. A program is a path
    of the guest, so the file's directory is the guest's /t, over an empty root (the image
    scratch) or over `root`, a directory or a rootfs pack. `launcher` is the words before `run`."""
    program = Path(program)
    where = ['--root', root] if root else []
    return [*launcher, 'run', *options, *where, '-v', HostMount(program.parent, '/t'),
            *([] if root else ['scratch']), f'/t/{program.name}']


def clean_environment(**overrides):
    environment = os.environ.copy()
    for name in ('KEEP_PHYSICAL_X18', 'TRACE_GUEST', 'VMIA_HOME',
                 'LD_PRELOAD', 'LD_LIBRARY_PATH', 'NODE_OPTIONS', 'PYTHONHOME', 'PYTHONPATH', 'PYTHONOPTIMIZE'):
        environment.pop(name, None)
    return environment | overrides


def run(command, payload=b'', environment=None, cwd=None, timeout=30, start_new_session=False):
    if isinstance(command[0], CrossOver):
        command = command[0].command(command[1:])
        environment = (environment if environment is not None else clean_environment()) | {'WINEDEBUG': '-all'}
        timeout = max(timeout, 90)
    else:
        # A host directory is named as this host names it (HostMount.__str__): CrossOver's names
        # it its own way, above.
        command = [str(part) if isinstance(part, HostMount) else part for part in command]
    return subprocess.run(command, capture_output=True, input=payload, timeout=timeout,
                          start_new_session=start_new_session,
                          cwd=cwd, env=environment if environment is not None else clean_environment())


def macos_program(vmia, binary, *arguments, options=()):
    """vmia on macOS runs a program in an instance of its own over a root directory: `binary` runs
    from its own directory, which is the root, read-only. `options` are more options of vmia run."""
    binary = Path(binary)
    return [vmia, 'run', *options, '--root', f'{binary.parent}:ro', '/' + binary.name, *arguments]


def run_options(command, *options):
    """`command` with more options of vmia run, when it is one (macos_program's); a native command
    as it is: what the options set (--debug shadow-stats, say) the native run has no part of."""
    if len(command) > 1 and command[1] == 'run':
        return [command[0], 'run', *options, *command[2:]]
    return list(command)


@contextmanager
def runtime_launcher(runtime):
    """Builds vmia and its worker bundle for one run (runtime/tools/build_macos.sh) and yields vmia."""
    with tempfile.TemporaryDirectory(prefix='elf-runtime-build-', dir='/private/tmp') as temporary:
        command = ['/bin/sh', runtime / 'build.sh', temporary]
        environment = clean_environment()
        result = run(command, environment=environment, timeout=120)
        if result.returncode:
            raise AssertionError(f'macOS build failed: exit={result.returncode}, stderr={result.stderr[-700:]!r}')
        yield Path(temporary) / 'vmia'


class MacosInstance:
    """A named instance of vmia on macOS (vmia run --name) over `root`, which lives as long as its
    first process, `keeper`: a program that runs until its standard input ends (as `/bin/busybox
    cat`, or the instance probe's `hold`). command() is the words that start one more process in it
    (vmia exec -i), stop() ends it as `vmia stop` does, close() lets the keeper go and waits.

    The instance's name is in a state directory of its own (VMIA_HOME), which every command it
    gives names, so that the tests share nothing with the user's instances. `home` is a host
    directory at the guest's /root, `serial` (HOST, GUEST) pairs of --serial, `options` more options
    of vmia run; the root is read-only unless `writable`."""

    def __init__(self, vmia, root, keeper, home=None, serial=(), options=(), writable=False, environment=None):
        self.vmia = vmia
        self.state = Path(tempfile.mkdtemp(prefix='vmia-state-', dir='/private/tmp'))
        self.name = 'suite-' + uuid.uuid4().hex[:12]
        command = [vmia, 'run', '--name', self.name, '--root', str(root) if writable else f'{root}:ro']
        if home is not None:
            command += ['-v', f'{home}:/root']
        for host_path, guest_path in serial:
            command += ['--serial', host_path, guest_path]
        command += [*options, *keeper]
        environment = (environment if environment is not None else clean_environment()) | {'VMIA_HOME': str(self.state)}
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                        stderr=subprocess.PIPE, env=environment)
        control = self.state / 'run' / self.name
        deadline = time.monotonic() + 10
        while not control.is_socket():
            if self.process.poll() is not None:
                error = self.process.stderr.read()
                self.close()
                raise AssertionError(f'instance exited during startup: {error!r}')
            if time.monotonic() > deadline:
                self.close()
                raise AssertionError('instance did not start')
            time.sleep(0.02)

    def _vmia(self, *words):
        return ['/usr/bin/env', f'VMIA_HOME={self.state}', self.vmia, *words]

    def command(self, *program):
        return self._vmia('exec', '-i', self.name, *program)

    def control(self, *words):
        """vmia's words about the instance: control('stop'), control('device', 'camera-attach')."""
        if words[0] == 'device':
            return self._vmia('device', self.name, *words[1:])
        return self._vmia(*words, self.name)

    def stop(self, timeout=10):
        """vmia stop, then the run's own status."""
        result = run(self.control('stop'), timeout=timeout)
        if result.returncode:
            raise AssertionError(f'vmia stop failed: {result.stderr!r}')
        return self.process.wait(timeout=timeout)

    def close(self):
        if self.process.poll() is None:
            self.process.stdin.close()
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                try:
                    self.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=5)
        for stream in (self.process.stdin, self.process.stderr):
            if stream and not stream.closed:
                stream.close()
        shutil.rmtree(self.state, ignore_errors=True)

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.close()


# Matrix backends ----------------------------------------------------------------------------------

class BackendUnavailable(Exception):
    """This host cannot run the cell; the message says why."""


IDENTITIES = ('', 'root')


@dataclass(frozen=True)
class Cell:
    """Where and how a case runs. `identity` is who the guest is: '' the unprivileged user (nobody,
    when the runner is root; tests/external/README.md, "Identities"), 'root' the superuser with
    every capability, which the worker gives a guest without being root on the host."""
    arch: str
    backend: str
    engine: str = ''
    cpu: str = 'host'
    identity: str = ''

    @property
    def id(self):
        engine = f'-{self.engine}' if self.engine else ''
        cpu = f'@{self.cpu}' if self.cpu != 'host' else ''
        identity = f'+{self.identity}' if self.identity else ''
        return f'{self.arch}-{self.backend}{engine}{cpu}{identity}'

    @staticmethod
    def parse(text):
        text, _, identity = text.partition('+')
        name, _, cpu = text.partition('@')
        arch, _, rest = name.partition('-')
        if identity not in IDENTITIES:
            raise ValueError(f'{text}+{identity}: the identities are {", ".join(i for i in IDENTITIES if i)}')
        for backend in BACKENDS:
            if rest == backend or rest.startswith(backend + '-'):
                cell = Cell(arch, backend, rest[len(backend) + 1:], cpu or 'host', identity)
                BACKENDS[backend].check(cell)
                return cell
        raise ValueError(f'{text}: unknown backend; cells are <arch>-<backend>[-<engine>][@<cpu>][+root] '
                         f'with a backend of {", ".join(BACKENDS)}')


@dataclass(frozen=True)
class Launch:
    argv: list
    env: dict
    user: object = None       # uid and gid to run as, or None for the invoking user


def drop_privileges():
    """Root runs guests as nobody: root on the host kernel would let the suites change the machine."""
    return UNPRIVILEGED if os.geteuid() == 0 else None


def unprivileged_identity():
    """The uid and gid of the unprivileged identity: nobody under a root runner, else the runner's."""
    return (UNPRIVILEGED, UNPRIVILEGED) if os.geteuid() == 0 else (os.geteuid(), os.getegid())


def tree_digest(paths):
    digest = hashlib.sha256()
    for path in sorted(paths):
        digest.update(str(path.relative_to(REPOSITORY)).encode() + b'\0' + path.read_bytes())
    return digest.hexdigest()


def runtime_digest():
    return tree_digest([path for path in RUNTIME.rglob('*') if path.is_file()
                        and path.suffix in ('.c', '.h', '.S', '.s', '.sh', '.txt', '.py', '.inc')])


class Backend:
    """One way of running guests. A backend is set up once per work directory (prepare) and then
    launches each case of a cell (launch). The run root R (tests/external/README.md, "Guest layout
    contract") is a host directory; guest_root is its guest path."""
    name = ''
    engines = ('',)
    cpus = ('host',)
    arches = ()
    timeout_multiplier = 1

    identities = ('',)

    @classmethod
    def check(cls, cell):
        if cell.identity not in cls.identities:
            raise ValueError(f'{cell.id}: {cls.name} runs guests as the unprivileged user only')
        if cell.engine not in cls.engines:
            raise ValueError(f'{cell.id}: {cls.name} has the engines {", ".join(e or "(none)" for e in cls.engines)}')
        if cell.cpu not in cls.cpus:
            raise ValueError(f'{cell.id}: {cls.name} has the CPU baselines {", ".join(cls.cpus)}')

    def __init__(self, cell, work, zig, log=print):
        self.cell, self.work, self.zig, self.log = cell, Path(work), zig, log

    def available(self):
        """Raises BackendUnavailable when this host cannot run the cell."""
        if HOST_ARCH not in self.arches or not platform.system() == 'Linux':
            raise BackendUnavailable(f'{self.cell.id} needs an {"/".join(self.arches)} Linux host')

    def prepare(self, root):
        """Builds what the cell needs and puts it where the guest's user can reach it, under root."""

    def guest_root(self, root):
        return str(root)

    def user(self):
        return drop_privileges()

    def launch(self, root, invocation):
        raise NotImplementedError

    def _build_once(self, name, digest, command):
        """Runs a build command ('{out}' standing for its output directory) into
        work/backends/<name>, unless it already ran there for digest. Runs sharing a work
        directory (one per suite, say) take turns."""
        out = self.work / 'backends' / name
        stamp = out / 'BUILD-KEY'
        out.parent.mkdir(parents=True, exist_ok=True)
        with open(out.parent / f'{name}.lock', 'w') as lock:
            lock_exclusive(lock)
            if stamp.is_file() and stamp.read_text().strip() == digest:
                return out
            if out.exists():
                shutil.rmtree(out)
            out.mkdir(parents=True)
            result = subprocess.run([str(out) if part == '{out}' else part for part in command], capture_output=True,
                                    text=True, errors='replace', env=clean_environment(ZIG=str(self.zig)))
            (out / 'build.log').write_text(result.stdout + result.stderr)
            if result.returncode:
                raise BackendUnavailable(f'{self.cell.id}: the worker did not build; see {out}/build.log')
            stamp.write_text(digest + '\n')
        return out


class LinuxNative(Backend):
    name = 'linux-native'
    arches = ('x86_64', 'aarch64')
    identities = IDENTITIES

    def available(self):
        super().available()
        if self.cell.arch != HOST_ARCH:
            raise BackendUnavailable(f'{self.cell.id} needs an {self.cell.arch} host')
        # Root's cases run as root on the host kernel: only where the machine may be changed (a
        # disposable one), never by dropping into a namespace, whose root the cases tell apart.
        if self.cell.identity == 'root' and os.geteuid() != 0:
            raise BackendUnavailable(f'{self.cell.id} needs a root runner')

    def user(self):
        return None if self.cell.identity == 'root' else drop_privileges()

    def launch(self, root, invocation):
        return Launch(list(invocation.argv), dict(invocation.env), self.user())


class LinuxWorker(Backend):
    name = 'linux-worker'
    engines = ('shadow',)
    cpus = CPU_BASELINES
    arches = ('x86_64',)
    identities = IDENTITIES

    def prepare(self, root):
        out = self._build_once('linux-worker', runtime_digest(), ['sh', str(RUNTIME / 'tools/build_linux.sh'), '{out}'])
        (root / 'runner').mkdir(exist_ok=True)
        shutil.copy2(out / 'vmia', root / 'runner/vmia')
        # The cell's user may not be the runner (a root runner's nobody), and the runner's umask
        # may be 0077 (.github/runner/service.conf): both reachable whatever it is.
        (root / 'runner').chmod(0o755)
        (root / 'runner/vmia').chmod(0o755)

    def launch(self, root, invocation):
        # The host's own root, with the invocation's environment as the guest's.
        # The guest's identity is the cell's, whoever runs the worker (the unprivileged user, as
        # every cell): root with set-ID programs honoured, as on the native root's kernel.
        if self.cell.identity == 'root':
            identity = ['--user', '0', '--allow-setuid']
        else:
            identity = ['--user', '%d:%d' % unprivileged_identity()]
        argv = [str(root / 'runner/vmia'), 'run', '--cpu', self.cell.cpu, *identity]
        for name, value in invocation.env.items():
            argv += ['-e', f'{name}={value}']
        return Launch([*argv, '--root', '/', *invocation.argv], dict(invocation.env), self.user())


def windows_path(path):
    """Wine sees the Linux file system as drive Z:."""
    return 'Z:' + str(path).replace('/', '\\')


class WindowsWine(Backend):
    name = 'windows-wine'
    engines = ('shadow',)
    cpus = CPU_BASELINES
    arches = ('x86_64',)
    timeout_multiplier = 4
    GUEST_ROOT = '/vmia-test'

    # How long wine's server, and with it the prefix's services, outlive the last case: longer than
    # any pause between cases, so that the services start once per run (start_services).
    SERVICES_LINGER = 60

    def available(self):
        super().available()
        self.wine = shutil.which(os.environ.get('WINE', 'wine'))
        if not self.wine:
            raise BackendUnavailable(f'{self.cell.id}: wine not found; set WINE')
        self.wineserver = shutil.which(os.environ.get('WINESERVER', 'wineserver'))
        if not self.wineserver:
            raise BackendUnavailable(f'{self.cell.id}: wineserver not found; set WINESERVER')

    def prepare(self, root):
        out = self._build_once('windows-x64-engine-test', runtime_digest(),
                               ['sh', str(RUNTIME / 'tools/build_windows.sh'), '{out}', '--arch', 'x86_64',
                                '--zig', str(self.zig), '--engine-test'])
        self.executable = out / 'vmia-engine-test.exe'
        self.prefix = os.environ.get('WINEPREFIX') or str(self.work / 'wineprefix')
        self.start_services()

    def environment(self):
        return {'HOME': os.environ.get('HOME', '/root'), 'PATH': '/usr/bin:/bin', 'WINEPREFIX': self.prefix,
                'WINEDEBUG': '-all'}

    def start_services(self):
        """Starts wine's server and the prefix's services (services.exe, rpcss.exe, ...). Wine
        would start them on the first launch that finds none, as daemons in sessions of their own
        that keep that launch's standard streams: the case would hold the services' streams and
        their start-up time, and they would start again in every pause between cases. Started here,
        with no streams, they last until SERVICES_LINGER seconds after the last case, and end by
        themselves, so that runs sharing the prefix (check_build.sh's U runs two suites at once) need
        not agree on who stops them. A server already running keeps its own linger time."""
        quiet = {'stdin': subprocess.DEVNULL, 'stdout': subprocess.DEVNULL, 'stderr': subprocess.DEVNULL,
                 'env': self.environment()}
        subprocess.run([self.wineserver, f'--persistent={self.SERVICES_LINGER}'], timeout=60, **quiet)
        result = subprocess.run([self.wine, 'wineboot'], timeout=300, **quiet)
        if result.returncode:
            raise BackendUnavailable(f'{self.cell.id}: wineboot failed in {self.prefix} (exit {result.returncode})')

    def guest_root(self, root):
        return self.GUEST_ROOT

    def user(self):
        return None           # the guest's identity is the worker's own

    def launch(self, root, invocation):
        program = invocation.argv[0]
        if not program.startswith(self.GUEST_ROOT + '/'):
            raise ValueError(f'{program} is not under the run root')
        argv = [self.wine, windows_path(self.executable), 'run']
        for name, value in invocation.env.items():
            argv += ['-e', f'{name}={value}']
        if self.cell.cpu != 'host':
            argv += ['--cpu', self.cell.cpu]
        # The run root at its guest path, over an empty root.
        argv += ['-v', f'{windows_path(root)}:{self.GUEST_ROOT}', 'scratch', *invocation.argv]
        return Launch(argv, self.environment(), None)


BACKENDS = {backend.name: backend for backend in (LinuxNative, LinuxWorker, WindowsWine)}


def backend_for(cell, work, zig, log=print):
    return BACKENDS[cell.backend](cell, work, zig, log)


# Running one launch -------------------------------------------------------------------------------

def _session_members(session):
    members = []
    for entry in os.scandir('/proc'):
        if not entry.name.isdigit():
            continue
        try:
            fields = Path(entry.path, 'stat').read_text().rsplit(')', 1)[1].split()
        except OSError:
            continue
        if int(fields[3]) == session:
            members.append(int(entry.name))
    return members


def kill_session(session):
    """Kills every process of a session: a case's whole process tree, whatever process groups its
    processes made (LTP's library puts each test in a group of its own)."""
    for _ in range(10):
        members = _session_members(session)
        if not members:
            return
        for pid in members:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        time.sleep(0.05)


def _session_memory(members):
    """Bytes the processes use: the sum of their proportional set sizes (Pss), which counts a page
    that n processes share as 1/n in each, so the wine or worker binary they all map counts once."""
    total = 0
    for pid in members:
        try:
            for line in Path(f'/proc/{pid}/smaps_rollup').read_text().splitlines():
                if line.startswith('Pss:'):
                    total += int(line.split()[1]) * 1024
                    break
        except (OSError, ValueError):
            continue
    return total


def _memory_total():
    for line in Path('/proc/meminfo').read_text().splitlines():
        if line.startswith('MemTotal:'):
            return int(line.split()[1]) * 1024
    raise OSError('/proc/meminfo has no MemTotal')


RUNNING = set()            # sessions of the launches running now
# A case may use at most this share of the host's memory. A guest that forks or allocates without
# bound would take the host's memory before its timeout, and the kernel would then kill the runner
# with every other case: LTP's futex_cmp_requeue01 forks 1000 waiters, which natively costs little
# but under wine is 1000 wine processes of about 20 MB. A count of processes would stop that case
# on every backend, where memory stops it only where it is a danger.
MEMORY_SHARE = 4


def kill_running():
    """Kills every case still running, for a runner that is itself being stopped."""
    for session in list(RUNNING):
        kill_session(session)


def _streams(process, wait):
    """The launch's standard streams, read until they end or for wait more seconds. A process
    outside the launch's session that holds them (one that made a session of its own, as a daemon
    does) would otherwise keep them open after the launch and its session ended."""
    try:
        return process.communicate(timeout=wait)
    except subprocess.TimeoutExpired as pending:
        process.wait()        # the launch has ended or been killed: only the holder is left
        return pending.output or b'', pending.stderr or b''


STREAMS_GRACE = 2.0        # seconds the streams may stay open after the launch has ended


def execute(launch, cwd, timeout, limit=1 << 20):
    """Runs a launch in a session of its own, with no standard input, and kills the session at the
    timeout, or when its processes use more than 1/MEMORY_SHARE of the host's memory
    (Completed.stopped says so). Standard streams are kept up to limit bytes each, and for at most
    STREAMS_GRACE seconds after the launch ended (_streams). The launch's umask is 022 whatever the
    runner's (a runner's service may set 0077, .github/runner/service.conf), so that the native
    results (cached and committed oracles, keyed without the umask) do not depend on which runner
    recorded them. 022 is what vmia gives its first guest process whatever its caller's
    (core/fd/files.c), where a native child inherits its caller's: a known difference
    (runtime/refactor/31-cli.md, "guest 的环境变量"), which this hides from the suites rather than
    tests. At the timeout the session's processes are described before they are killed (`state`).
    Returns the fields of tests/external/bridge.py's Completed."""
    started = time.monotonic()
    memory_limit = _memory_total() // MEMORY_SHARE
    extra = {}
    if launch.user is not None:
        extra = {'user': launch.user, 'group': launch.user, 'extra_groups': []}
    process = subprocess.Popen(launch.argv, cwd=cwd, env=launch.env, stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True,
                               umask=0o022, **extra)
    RUNNING.add(process.pid)
    timed_out, stopped, state = False, '', ''
    try:
        while True:
            try:
                stdout, stderr = process.communicate(timeout=min(1.0, max(0.0, started + timeout - time.monotonic())))
                break
            except subprocess.TimeoutExpired:
                if process.poll() is not None:
                    kill_session(process.pid)
                    stdout, stderr = _streams(process, STREAMS_GRACE)
                    break
                if time.monotonic() >= started + timeout:
                    timed_out = True
                    state = _state(process.pid)
                elif (used := _session_memory(members := _session_members(process.pid))) > memory_limit:
                    stopped = (f'more than 1/{MEMORY_SHARE} of the memory ({used >> 20} MiB in '
                               f'{len(members)} processes)')
                else:
                    continue
                kill_session(process.pid)
                stdout, stderr = _streams(process, STREAMS_GRACE)
                break
    finally:
        kill_session(process.pid)
        RUNNING.discard(process.pid)
    status = process.returncode
    return {'exit_status': None if status < 0 or timed_out else status,
            'signal': -status if status < 0 and not timed_out else None, 'timed_out': timed_out,
            'stdout': stdout[:limit], 'stderr': stderr[:limit], 'duration': time.monotonic() - started,
            'stopped': stopped, 'state': state}


def _state(session):
    """What a session that ran out of time was doing (tests/flaky/state.py), which stops it. A
    report that cannot be made says why: the case has failed whatever it says."""
    try:
        return state_report.report(sorted(_session_members(session)))
    except (OSError, ValueError, IndexError, struct.error) as error:
        return f'state: not read: {error!r}\n'
