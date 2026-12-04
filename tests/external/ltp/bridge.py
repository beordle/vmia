"""The LTP bridge: testcases/kernel/syscalls, built with LTP's own configure and Makefiles.

Build: LTP's generated configure, out of tree, with zig as the cross compiler and an empty
pkg-config path, then libltp, the libs/ the tests link, and every needed leaf directory of
testcases/kernel/syscalls in parallel (README.md, "LTP bridge"). The binaries are then linked into
LTPROOT/testcases/bin, LTP's installed layout, which is the PATH of every case and where LTP's
library finds the helpers a test copies (resource files). Cases are the lines of runtest/syscalls;
each runs under support/init.c, so that its parent is not pid 1.
"""

import fnmatch
import functools
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import bridge as common  # noqa: E402

UPSTREAM = common.EXTERNAL / 'ltp' / 'upstream'
SYSCALLS = 'testcases/kernel/syscalls'
BIN = 'ltproot/testcases/bin'    # LTPROOT/testcases/bin of a build
INIT = 'ltproot/init'            # support/init.c, built
DEFAULT_TIMEOUT = 30         # lib/tst_test.c: DEFAULT_TIMEOUT
RUNTIME_MUL = 0.1            # LTP_RUNTIME_MUL: long-running stress loops run a tenth of their time
VARIANT_ALLOWANCE = 2        # a test with variants runs its whole timeout once per variant
SUFFIXES = ('_64', '_16')    # runtest names for the same source built with another type width

# Bits of an LTP exit status (include/tst_res_flags.h).
TFAIL, TBROK, TWARN, TCONF = 1, 2, 4, 32
SIGNALLED = 128              # init's status for a case killed by a signal it could not raise itself
# A failure line of the new API ('file.c:12: TFAIL: message') or the legacy one
# ('tag  1  TFAIL  :  file.c:12: message').
# A name made from a mkstemp()-style template, 'udsockXXXXXX' or tst_tmpdir()'s 'LTP_xxxXXXXXX': the
# six random characters mix cases (or letters and digits) where the fixed prefix is lower case, so
# put the Xs back. Not in common.normalise: gVisor's CamelCase names (PosixError) look the same.
TEMPLATE_NAME = re.compile(r'\b([A-Za-z_]*[a-z_]{3})(?=[A-Za-z0-9]{6}\b)'
                           r'(?=[A-Za-z0-9]*(?:[A-Z][a-z0-9]|[a-z0-9][A-Z]))[A-Za-z0-9]{6}\b')
RESULT_LINE = re.compile(r'^(?:\S+:\d+: |\S+\s+\d+\s+)?(TFAIL|TBROK)\b\s*:?\s*(?:\S+:\d+: )?(.*)$', re.M)
SETTING = re.compile(r'\.(timeout|runtime|min_runtime)\s*=\s*(\w+)')


class Ltp(common.Bridge):
    name = 'ltp'
    components = ('ltp',)
    staged = ('ltproot',)

    # Build ------------------------------------------------------------------------------------------

    def build(self, arch, out, zig, patterns=None, jobs=None, log=print):
        out = Path(out)
        common.prepare_build(out, self.build_key(zig, arch))
        tool = common.ZigTool(zig, arch)
        if not (out / 'include/mk/config.mk').is_file():
            empty = out / 'pkgconfig-empty'
            empty.mkdir(exist_ok=True)
            env = common.build_environment(PKG_CONFIG_LIBDIR=str(empty), PKG_CONFIG_PATH='',
                                           CC=tool.cc, AR=tool.ar, RANLIB=tool.ranlib,
                                           CFLAGS=' '.join(common.guest_flags(arch)),
                                           LDFLAGS=' '.join(common.guest_link_flags(arch)))
            result = subprocess.run([UPSTREAM / 'configure', f'--host={arch}-linux-musl',
                                     f'--build={os.uname().machine}-pc-linux-gnu'],
                                    cwd=out, env=env, capture_output=True, text=True, errors='replace')
            (out / 'configure.log').write_text(result.stdout + result.stderr)
            if result.returncode:
                raise common.BuildError(f'LTP configure for {arch} failed; see {out}/configure.log')
        self._make(out, ['lib'] + [f'libs/{name}' for name in self._libraries()], jobs, log)
        directories = self._directories(patterns)
        self._make(out, directories, jobs, log)
        self._install(out, directories)
        self._init(out, tool, arch)

    def _make(self, out, directories, jobs, log):
        commands = []
        for directory in directories:
            (out / directory).mkdir(parents=True, exist_ok=True)
            commands.append((directory, ['make', '-k', '-C', out / directory, '-f', UPSTREAM / directory / 'Makefile',
                                         f'top_srcdir={UPSTREAM}', f'top_builddir={out}'], out))
        for directory, (status, output) in common.run_parallel(commands, jobs).items():
            path = out / 'logs' / (directory.replace('/', '_') + '.log')
            path.parent.mkdir(exist_ok=True)
            path.write_text(output)
            if status:
                log(f'ltp: {directory} did not build completely ({path})')

    def _libraries(self):
        names = set()
        for makefile in (UPSTREAM / SYSCALLS).rglob('Makefile'):
            for line in makefile.read_text(errors='replace').splitlines():
                if line.startswith('LTPLIBS'):
                    names.update(line.split('=', 1)[1].split())
        return sorted(names)

    @functools.cache
    def _leaves(self):
        """Leaf directories, and the directory that builds each binary name."""
        leaves, owner = [], {}
        for makefile in sorted((UPSTREAM / SYSCALLS).rglob('Makefile')):
            if 'generic_leaf_target' not in makefile.read_text(errors='replace'):
                continue
            directory = makefile.parent.relative_to(UPSTREAM).as_posix()
            leaves.append(directory)
            owner.setdefault(makefile.parent.name, directory)
            for source in makefile.parent.glob('*.c'):
                owner.setdefault(source.stem, directory)
        return leaves, owner

    def _owner(self, binary, owner):
        if binary in owner:
            return owner[binary]
        for suffix in SUFFIXES:
            if binary.endswith(suffix) and binary[:-len(suffix)] in owner:
                return owner[binary[:-len(suffix)]]
        return None

    def _directories(self, patterns):
        leaves, owner = self._leaves()
        if patterns is None:
            return leaves
        wanted = {self._owner(case.argv[0], owner) for case in self._runtest()
                  if any(fnmatch.fnmatchcase(case.id, pattern) for pattern in patterns)}
        return sorted(directory for directory in wanted if directory)

    def _install(self, out, directories):
        """Links every executable the leaf directories built into LTPROOT/testcases/bin."""
        bin_dir = out / BIN
        bin_dir.mkdir(parents=True, exist_ok=True)
        for directory in directories:
            for path in (out / directory).iterdir():
                if path.is_file() and os.access(path, os.X_OK) and path.suffix not in ('.o', '.a'):
                    common.link_file(path, bin_dir / path.name)
            # Scripts and data a test finds through PATH (execve's helpers, for one) come from source.
            for path in (UPSTREAM / directory).iterdir():
                if path.is_file() and os.access(path, os.X_OK) and not (bin_dir / path.name).exists():
                    shutil.copy2(path, bin_dir / path.name)

    def _init(self, out, tool, arch):
        source = common.EXTERNAL / 'ltp' / 'support' / 'init.c'
        result = subprocess.run([*shlex.split(tool.cc), *common.guest_flags(arch), *common.guest_link_flags(arch),
                                 '-o', out / INIT, source], capture_output=True, text=True, errors='replace')
        if result.returncode:
            raise common.BuildError(f'LTP init for {arch} did not build:\n{result.stderr[-2000:]}')

    # Cases ------------------------------------------------------------------------------------------

    def _runtest(self):
        _, owner = self._leaves()
        cases = []
        for line in (UPSTREAM / 'runtest/syscalls').read_text().splitlines():
            fields = shlex.split(line, comments=True)
            if len(fields) < 2:
                continue
            tag, argv = fields[0], tuple(fields[1:])
            directory = self._owner(argv[0], owner)
            family = Path(directory).name if directory else argv[0]
            cases.append(common.Case(tag, family, self._timeout(argv[0], directory), argv))
        return cases

    def _timeout(self, binary, directory):
        settings = {}
        if directory:
            stem = binary
            for suffix in SUFFIXES:
                if not (UPSTREAM / directory / f'{stem}.c').exists() and stem.endswith(suffix):
                    stem = stem[:-len(suffix)]
            source = UPSTREAM / directory / f'{stem}.c'
            if source.exists():
                settings = dict(SETTING.findall(source.read_text(errors='replace')))
        timeout = settings.get('timeout', '0')
        if not timeout.isdigit():     # TST_UNLIMITED_TIMEOUT
            return 1800.0
        runtime = max(int(settings.get('runtime', '0') if settings.get('runtime', '0').isdigit() else 0),
                      int(settings.get('min_runtime', '0') if settings.get('min_runtime', '0').isdigit() else 0))
        return float((DEFAULT_TIMEOUT + int(timeout)) * VARIANT_ALLOWANCE + math.ceil(runtime * RUNTIME_MUL))

    def cases(self, arch, out):
        return self._runtest()

    def binary(self, case, out):
        return Path(out) / BIN / case.argv[0]

    def invocation(self, case, guest, timeout_multiplier):
        bin_dir = f'{guest.build}/{BIN}'
        return common.Invocation(
            argv=[f'{guest.build}/{INIT}', f'{bin_dir}/{case.argv[0]}', *case.argv[1:]],
            env={'PATH': f'{bin_dir}:/usr/bin:/bin', 'TMPDIR': guest.scratch, 'HOME': guest.scratch,
                 'LTPROOT': f'{guest.build}/ltproot', 'LTP_COLORIZE_OUTPUT': '0',
                 'LTP_TIMEOUT_MUL': str(timeout_multiplier), 'LTP_RUNTIME_MUL': str(RUNTIME_MUL),
                 'LC_ALL': 'C'})

    # Results ----------------------------------------------------------------------------------------

    def result(self, case, completed):
        text = (completed.stdout + completed.stderr).decode('utf-8', errors='replace')
        detail = {}
        summary = re.search(r'^Summary:\n((?:\w+ +\d+\n?)+)', text, re.M)
        if summary:
            detail = {key: int(value) for key, value in re.findall(r'^(\w+) +(\d+)', summary.group(1), re.M)}
        first = RESULT_LINE.search(text)
        # The test's own name (in its IPC file, say) would keep apart failures that are the same.
        message = first.group(2).replace(case.id, 'TEST').replace(case.argv[0], 'TEST') if first else ''
        message = TEMPLATE_NAME.sub(r'\1XXXXXX', message)
        signature = common.normalise(f'{first.group(1)}: {message}') if first else ''
        errnos = common.errno_names(first.group(2)) if first else ()
        call = common.failing_call(first.group(2)) if first else ''
        if completed.timed_out or 'Test timeouted, sending SIGKILL' in text:
            return common.CaseResult('timeout', signature or 'timeout', errnos, detail, call)
        if completed.signal is not None:
            return common.CaseResult('crash', f'signal {completed.signal}', errnos, detail, call)
        status = completed.exit_status
        if status > SIGNALLED:
            return common.CaseResult('crash', f'signal {status - SIGNALLED}', errnos, detail, call)
        if status & ~(TFAIL | TBROK | TWARN | TCONF):
            return common.CaseResult('broken', signature or f'exit {status}', errnos, detail, call)
        if status & TBROK:
            return common.CaseResult('broken', signature, errnos, detail, call)
        if status & TFAIL:
            return common.CaseResult('fail', signature, errnos, detail, call)
        if status & TCONF:
            first_conf = re.search(r'\bTCONF:?\s*(.*)$', text, re.M)
            return common.CaseResult('unsupported', common.normalise(first_conf.group(1)) if first_conf else '',
                                     (), detail)
        return common.CaseResult('pass', '', (), detail)


BRIDGE = Ltp()
