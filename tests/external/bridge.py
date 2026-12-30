"""The interface every external suite's bridge implements, and what bridges share.

A bridge builds a suite's upstream tests as static Linux ELFs, lists its cases, says how to run one
case, and maps the suite's own result to a common one (tests/external/README.md, section 3). It
never sees a backend: the runner (tests/external/matrix.py) launches what the bridge describes.
"""

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

EXTERNAL = Path(__file__).resolve().parent
ARCHES = ('x86_64', 'aarch64')
STATUSES = ('pass', 'fail', 'broken', 'unsupported', 'timeout', 'crash', 'build-error')


@dataclass(frozen=True)
class Case:
    id: str                  # stable and unique in the suite
    family: str              # what the case exercises, for clustering
    timeout: float           # seconds on linux-native; cells scale it
    argv: tuple              # argv, argv[0] relative to the build directory
    exclusive: bool = False  # must run with no other case in parallel


@dataclass(frozen=True)
class GuestLayout:
    build: str               # guest path of the build directory (read-only)
    scratch: str             # guest path of the case's own empty, writable directory


@dataclass(frozen=True)
class Invocation:
    argv: list               # argv[0] is the ELF, as a guest path
    env: dict                # the complete guest environment


@dataclass(frozen=True)
class Completed:
    exit_status: object      # int, or None when killed by a signal or the timeout
    signal: object           # int or None
    timed_out: bool
    stdout: bytes
    stderr: bytes
    duration: float
    stopped: str = ''        # the limit the runner stopped the case for (backends.execute), or ''
    state: str = ''          # what its processes were doing when it ran out of time (tests/flaky/state.py)


@dataclass(frozen=True)
class CaseResult:
    status: str
    signature: str = ''
    errnos: tuple = ()
    detail: dict = field(default_factory=dict)
    call: str = ''           # the call that failed, constants kept: failing_call()


class BuildError(Exception):
    """The build as a whole cannot go on (configure failed, a library every case needs did not
    build). A single test that does not compile is not one: its case reports build-error."""


class Bridge:
    """Base class: subclasses set name and components and implement the methods below."""
    name = ''
    components = ()
    staged = ()               # the parts of a build the guests use, relative to it
    build_version = 1         # raise when the bridge changes how it builds
    # The guest identities its cases may run as (backends.IDENTITIES; README, "Identities"): ''
    # alone unless running every case natively as root changes nothing outside the case.
    identities = ('',)

    def build(self, arch, out, zig, patterns=None, jobs=None, log=print):
        """Builds static PIE Linux ELFs for arch into out: for the cases whose ids match one of
        patterns (fnmatch), or for all. Incremental and parallel."""
        raise NotImplementedError

    def cases(self, arch, out):
        """The suite's cases for a build in out."""
        raise NotImplementedError

    def binary(self, case, out):
        """The host path of the ELF a case runs; a case whose binary is missing is a build-error."""
        raise NotImplementedError

    def invocation(self, case, guest, timeout_multiplier):
        """How to run one case, in guest paths (GuestLayout)."""
        raise NotImplementedError

    def result(self, case, completed):
        """The suite's own result, as a CaseResult. A pure function of Completed."""
        raise NotImplementedError

    # Batches: optional. A bridge whose suite can run several cases in one process says which cases
    # may share one (batch_key), how to run them together, and how to cut the batch's output into
    # each case's own Completed. A case the batch's output does not decide (the batch crashed or
    # timed out before it ended) is run again alone, so batching never changes a result's meaning.

    def batch_key(self, case):
        """Cases with equal keys may run in one process; None runs the case alone."""
        return None

    def batch_invocation(self, cases, guest, timeout_multiplier):
        raise NotImplementedError

    def split(self, cases, completed):
        """{case id: Completed} for the cases of a batch whose own outcome completed shows."""
        raise NotImplementedError

    def build_key(self, zig, arch):
        """What a build depends on: the vendored trees, the build-system services in support/, the
        flags, the compiler and build_version, which a bridge raises when it changes how it builds.
        The rest of a bridge (cases, results) can change without a rebuild."""
        digest = hashlib.sha256(json.dumps([arch, self.build_version, guest_flags(arch),
                                            guest_link_flags(arch)]).encode())
        for component in self.components:
            digest.update((EXTERNAL / component / 'UPSTREAM.txt').read_bytes())
        for path in sorted((EXTERNAL / self.name / 'support').rglob('*')):
            if path.is_file():
                digest.update(path.read_bytes())
        digest.update(subprocess.run([zig, 'version'], capture_output=True, text=True).stdout.encode())
        return digest.hexdigest()


def prepare_build(out, key):
    """Makes out a build directory for key: one built from anything else starts over."""
    stamp = out / 'BUILD-KEY'
    if out.exists() and (not stamp.is_file() or stamp.read_text().strip() != key):
        shutil.rmtree(out)
    out.mkdir(parents=True, exist_ok=True)
    stamp.write_text(key + '\n')


@dataclass(frozen=True)
class ZigTool:
    """zig as the cross compiler for one guest architecture."""
    zig: str
    arch: str

    @property
    def cc(self):
        return f'{self.zig} cc -target {self.arch}-linux-musl'

    @property
    def cxx(self):
        return f'{self.zig} c++ -target {self.arch}-linux-musl'

    @property
    def ar(self):
        return f'{self.zig} ar'

    @property
    def ranlib(self):
        return f'{self.zig} ranlib'


def build_environment(**overrides):
    """The host environment for a build, without what would make it find the host's own libraries
    or flags."""
    environment = {name: value for name, value in os.environ.items()
                   if name not in ('CFLAGS', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS', 'LIBS', 'MAKEFLAGS', 'MFLAGS',
                                   'CC', 'CXX', 'AR', 'RANLIB', 'PKG_CONFIG_PATH', 'PKG_CONFIG_LIBDIR')}
    return environment | overrides


def link_file(source, target):
    """target becomes the same file as source: a hard link, or a copy across file systems."""
    if target.exists() or target.is_symlink():
        target.unlink()
    try:
        os.link(source, target)
    except OSError:
        shutil.copy2(source, target)


def load_bridge(name):
    path = EXTERNAL / name / 'bridge.py'
    if not path.is_file():
        raise ValueError(f'no suite {name} (tests/external/{name}/bridge.py)')
    spec = importlib.util.spec_from_file_location(f'external_{name}_bridge', path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module.BRIDGE


def suites():
    return sorted(path.parent.name for path in EXTERNAL.glob('*/bridge.py'))


def zig_target(arch):
    return ['-target', f'{arch}-linux-musl']


def guest_flags(arch):
    """Flags every guest ELF is built with: static PIE, no debug information, source paths relative
    to tests/external (so the binaries do not depend on where the checkout is), and for aarch64 the
    register and page-size rules of the macOS worker (tests/elf-runtime/README.md)."""
    flags = ['-O2', '-g0', '-fPIE', f'-ffile-prefix-map={EXTERNAL}/=']
    if arch == 'aarch64':
        flags.append('-ffixed-x18')
    return flags


def guest_link_flags(arch):
    flags = ['-static', '-pie', '-s']
    if arch == 'aarch64':
        flags.append('-Wl,-z,max-page-size=16384')
    return flags


def run_parallel(commands, jobs, log=None):
    """Runs (key, argv, cwd) build commands, at most jobs at a time, in build_environment().
    Returns {key: (status, output)}."""
    environment = build_environment()

    def one(item):
        key, argv, cwd = item
        result = subprocess.run(argv, cwd=cwd, env=environment, capture_output=True, text=True,
                                errors='replace')
        return key, (result.returncode, result.stdout + result.stderr)
    results = {}
    with ThreadPoolExecutor(max_workers=jobs or os.cpu_count()) as pool:
        for key, outcome in pool.map(one, commands):
            results[key] = outcome
            if log and outcome[0]:
                log(f'{key}: failed\n{outcome[1][-2000:]}')
    return results


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + '.tmp')
    temporary.write_text(json.dumps(value, indent=1, sort_keys=False) + '\n')
    temporary.replace(path)


ERRNO_NAME = re.compile(r'\bE[A-Z0-9]{2,15}\b')
NOT_ERRNOS = {'EOF', 'ELF', 'EXIT', 'ERROR', 'EXPECT', 'EXPECTED', 'EQ', 'ENV', 'ELF64'}


# Linux's errno numbers (asm-generic/errno-base.h and errno.h; x86-64 and aarch64 share them), not
# the host's: the runner may run on macOS, whose numbers differ.
LINUX_ERRNOS = (
    'EPERM ENOENT ESRCH EINTR EIO ENXIO E2BIG ENOEXEC EBADF ECHILD EAGAIN ENOMEM EACCES EFAULT ENOTBLK '
    'EBUSY EEXIST EXDEV ENODEV ENOTDIR EISDIR EINVAL ENFILE EMFILE ENOTTY ETXTBSY EFBIG ENOSPC ESPIPE EROFS '
    'EMLINK EPIPE EDOM ERANGE EDEADLK ENAMETOOLONG ENOLCK ENOSYS ENOTEMPTY ELOOP - ENOMSG EIDRM ECHRNG '
    'EL2NSYNC EL3HLT EL3RST ELNRNG EUNATCH ENOCSI EL2HLT EBADE EBADR EXFULL ENOANO EBADRQC EBADSLT - EBFONT '
    'ENOSTR ENODATA ETIME ENOSR ENONET ENOPKG EREMOTE ENOLINK EADV ESRMNT ECOMM EPROTO EMULTIHOP EDOTDOT '
    'EBADMSG EOVERFLOW ENOTUNIQ EBADFD EREMCHG ELIBACC ELIBBAD ELIBSCN ELIBMAX ELIBEXEC EILSEQ ERESTART '
    'ESTRPIPE EUSERS ENOTSOCK EDESTADDRREQ EMSGSIZE EPROTOTYPE ENOPROTOOPT EPROTONOSUPPORT ESOCKTNOSUPPORT '
    'EOPNOTSUPP EPFNOSUPPORT EAFNOSUPPORT EADDRINUSE EADDRNOTAVAIL ENETDOWN ENETUNREACH ENETRESET '
    'ECONNABORTED ECONNRESET ENOBUFS EISCONN ENOTCONN ESHUTDOWN ETOOMANYREFS ETIMEDOUT ECONNREFUSED '
    'EHOSTDOWN EHOSTUNREACH EALREADY EINPROGRESS ESTALE EUCLEAN ENOTNAM ENAVAIL EISNAM EREMOTEIO EDQUOT '
    'ENOMEDIUM EMEDIUMTYPE ECANCELED ENOKEY EKEYEXPIRED EKEYREVOKED EKEYREJECTED EOWNERDEAD '
    'ENOTRECOVERABLE ERFKILL EHWPOISON').split()
# An errno given as a number: gVisor's 'PosixError(errno=97 ...)', LTP's 'errno=22', 'errno 22'.
ERRNO_NUMBER = re.compile(r'\b(errno[= ]?)(\d+)\b')


def errno_numbers_named(text):
    """text with errno numbers replaced by their Linux names, so failures cluster by errno."""
    def name(match):
        number = int(match.group(2))
        known = 0 < number <= len(LINUX_ERRNOS) and LINUX_ERRNOS[number - 1] != '-'
        return match.group(1) + (LINUX_ERRNOS[number - 1] if known else match.group(2))
    return ERRNO_NUMBER.sub(name, text)


def errno_names(text):
    names = []
    for name in ERRNO_NAME.findall(errno_numbers_named(text)):
        if name not in NOT_ERRNOS and name not in names:
            names.append(name)
    return tuple(names)


CALL = re.compile(r'\b([A-Za-z_][A-Za-z0-9_]*)\(')
NOT_CALLS = {'PosixError', 'sizeof', 'errno', 'Value', 'IsPosixErrorOkAndHolds', 'SyscallSucceeds',
             'SyscallFails', 'SyscallFailsWithErrno', 'SyscallSucceedsWithValue', 'RetryEINTR',
             'InForkedProcess', 'CheckFailure'}
RETRIED = re.compile(r'\bRetryEINTR\((\w+)\)\(')   # gVisor's RetryEINTR(read)(fd, ...) is read(fd, ...)


def call_name(name):
    """A call's name as the syscall's: gVisor's wrappers are CamelCase (CopyFileRange, Socket)."""
    if name[0].isupper() and not name.isupper():
        return re.sub(r'(?<=[a-z0-9])(?=[A-Z])', '_', name).lower()
    return name
CONSTANT = re.compile(r'-?(0x[0-9a-fA-F]+|0[0-7]*|[1-9]\d*)')   # C integer literals


def c_integer(text):
    """The value of a C integer literal: hexadecimal, octal (0700) or decimal."""
    digits = text.lstrip('-')
    value = int(digits, 16 if digits.startswith('0x') else 8 if digits.startswith('0') else 10)
    return -value if text.startswith('-') else value


def failing_call(message):
    """The call a failure message names, with the constants among its arguments kept and every
    other argument (a variable, an expression, a pointer, a path) as _: socket(1, 5, 0),
    getsockopt(_, 6, 9, _, _). The call right after gVisor's 'PosixError(...)' when there is one,
    else the first call; '' when there is none. Summaries group failures by it, which tells apart
    what a message normalised to N hides: which socket type, which option, which syscall. A
    wrapper's name is the syscall's (call_name), and macros (all capitals) are not calls."""
    message = RETRIED.sub(r'\1(', message)
    calls = []
    for match in CALL.finditer(message):
        depth, end = 0, match.end() - 1
        for end in range(match.end() - 1, len(message)):
            depth += {'(': 1, ')': -1}.get(message[end], 0)
            if depth == 0:
                break
        else:
            continue
        calls.append((match.start(), match.group(1), message[match.end():end]))
    after_error = [call for call in calls if message[:call[0]].rstrip().endswith(')')
                   and 'PosixError(' in message[:call[0]]]
    chosen = next((call for call in after_error + calls
                   if call[1] not in NOT_CALLS and not call[1].isupper()), None)
    if not chosen:
        return ''
    arguments, depth, current = [], 0, ''
    for char in chosen[2]:
        if char == ',' and depth == 0:
            arguments.append(current)
            current = ''
            continue
        depth += {'(': 1, ')': -1}.get(char, 0)
        current += char
    if current.strip():
        arguments.append(current)
    shown = []
    for argument in (argument.strip() for argument in arguments):
        if CONSTANT.fullmatch(argument):
            value = c_integer(argument)
            shown.append(argument if -4096 < value < 1 << 16 else 'N')
        else:
            shown.append('_')
    return f'{call_name(chosen[1])}({", ".join(shown)})'


def normalise(text):
    """A failure message without what changes from run to run: paths, numbers, addresses."""
    text = errno_numbers_named(text)
    text = re.sub(r'[\w.+-]*(/[\w.+-]+)+/', '', text)
    text = re.sub(r'0x[0-9a-fA-F]+', 'ADDR', text)
    text = re.sub(r'\b\d+\b', 'N', text)
    return ' '.join(text.split())[:300]
