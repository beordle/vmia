"""The gVisor bridge: test/syscalls/linux, built from the build graph gVisor's own BUILD files give.

The four BUILD files are evaluated as Python with stub definitions for the Starlark rules
(README.md, "gVisor bridge"). That yields every cc_library and cc_binary with its sources and
dependencies, and every syscall_test with its size, so no file list is kept here. The libraries
the tests link (googletest, abseil-cpp, Google Benchmark) are vendored components compiled
unmodified into one static archive each; Bazel's runfiles library is the one build-system service
the bridge provides itself (support/).
"""

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import bridge as common  # noqa: E402

HERE = Path(__file__).resolve().parent
UPSTREAM = HERE / 'upstream'
SUPPORT = HERE / 'support'
PACKAGES = ('test/syscalls', 'test/syscalls/linux', 'test/syscalls/linux/rseq', 'test/util')
BAZEL_ARCH = {'x86_64': 'amd64', 'aarch64': 'arm64'}
SIZE_TIMEOUT = {'small': 60.0, 'medium': 300.0, 'large': 900.0, 'enormous': 3600.0}  # Bazel's defaults
CXXFLAGS = ('-std=c++17', '-Wno-deprecated-declarations', '-Wno-unused-command-line-argument')
LIST_TIMEOUT = 60
GTEST_MARKER = re.compile(r'^\[ *(RUN|OK|FAILED|SKIPPED) *\] (\S+?)(?:,| \(|$)')
# NewTempAbsPath()'s names, 'gvisor_test_temp_<counter>_<nanoseconds>': the time changes every run.
TEMP_NAME = re.compile(r'\bgvisor_test_temp_\d+_\d+')


# The libraries, as vendored components: where their sources are, how to compile them.
@dataclass(frozen=True)
class Library:
    component: str
    includes: tuple
    sources: object           # a function of the component's root giving its sources
    defines: tuple = ()

    @property
    def root(self):
        return common.EXTERNAL / self.component / 'upstream'


def _abseil_sources(root):
    # Every source but the few programs among them (table generators, benchmarks).
    return [path for path in sorted((root / 'absl').rglob('*.cc'))
            if not re.search(rb'^int main\(', path.read_bytes(), re.M)]


LIBRARIES = (
    Library('abseil-cpp', ('.',), _abseil_sources),
    Library('googletest', ('googletest/include', 'googlemock/include', 'googletest', 'googlemock'),
            lambda root: [root / 'googletest/src/gtest-all.cc', root / 'googlemock/src/gmock-all.cc']),
    Library('benchmark', ('include',),
            lambda root: [path for path in sorted((root / 'src').glob('*.cc')) if path.name != 'benchmark_main.cc'],
            ('HAVE_POSIX_REGEX', 'BENCHMARK_STATIC_DEFINE')),
)


# The build graph ------------------------------------------------------------------------------------

@dataclass
class Target:
    label: str
    kind: str                 # cc_library, cc_binary
    srcs: list
    deps: list
    defines: list
    copts: list
    linkopts: list
    data: list
    malloc: str = ''


@dataclass
class SyscallTest:
    label: str
    size: str
    shard_count: int
    allow_native: bool
    args: list


@dataclass
class Graph:
    arch: str
    targets: dict = field(default_factory=dict)
    tests: list = field(default_factory=list)


class _Inert(list):
    """What a name a load() brings in stands for when the bridge has no definition of it: callable,
    and an empty list in expressions (deps = coreutil() + [...])."""

    def __call__(self, *args, **kwargs):
        return _Inert()


class _Scope(dict):
    def __missing__(self, name):
        return _Inert()


def _label(package, name):
    if name.startswith(':'):
        return f'//{package}{name}'
    if name.startswith('//') and ':' not in name:
        return f'{name}:{name.rsplit("/", 1)[-1]}'
    if '//' not in name and not name.startswith('@'):
        return f'//{package}:{name}'
    return name


def load_graph(arch):
    """Evaluates gVisor's BUILD files for arch."""
    graph = Graph(arch)
    bazel_arch = BAZEL_ARCH[arch]

    for package in PACKAGES:
        directory = UPSTREAM / package

        def select(choices, no_match_error=''):
            for key in (f'//tools:{bazel_arch}', f'@platforms//cpu:{arch}', 'linux', '//conditions:default'):
                if key in choices:
                    return choices[key]
            return []

        def select_arch(amd64=None, arm64=None, default=(), no_match_error='', **_):
            chosen = {'amd64': amd64, 'arm64': arm64}[bazel_arch]
            return default if chosen is None else chosen

        def select_system(linux=(), **_):
            return list(linux)

        def glob(include, exclude=(), **_):
            found = {path for pattern in include for path in directory.glob(pattern) if path.is_file()}
            found -= {path for pattern in exclude for path in directory.glob(pattern)}
            return sorted(path.relative_to(directory).as_posix() for path in found)

        def rule(kind):
            def define(name, srcs=(), hdrs=(), deps=(), defines=(), copts=(), linkopts=(), data=(), malloc='', **_):
                label = f'//{package}:{name}'
                graph.targets[label] = Target(
                    label, kind, [f'{package}/{src}' for src in list(srcs) + list(hdrs) if not src.startswith(':')],
                    [_label(package, dep) for dep in deps], list(defines), list(copts), list(linkopts),
                    [_label(package, item) for item in data], _label(package, malloc) if malloc else '')
            return define

        def syscall_test(test, size='small', shard_count=1, allow_native=True, args=(), **_):
            graph.tests.append(SyscallTest(_label(package, test), size,
                                           shard_count if isinstance(shard_count, int) else 1,
                                           allow_native, list(args)))

        scope = _Scope(select=select, select_arch=select_arch, select_system=select_system, glob=glob,
                       select_gtest=lambda: ['@com_google_googletest//:gtest'],
                       cc_library=rule('cc_library'), cc_binary=rule('cc_binary'), cc_test=rule('cc_test'),
                       syscall_test=syscall_test, gbenchmark='@com_google_benchmark//:benchmark',
                       gbenchmark_internal='@com_google_benchmark//:benchmark_internal')
        scope['load'] = lambda *names, **_: None
        source = (directory / 'BUILD').read_text()
        exec(compile(source, str(directory / 'BUILD'), 'exec'), {'__builtins__': __builtins__}, scope)
    return graph


def closure(graph, label):
    """The gVisor targets label depends on, itself included, in dependency order."""
    order, seen = [], set()

    def visit(name):
        if name in seen or name not in graph.targets:
            return
        seen.add(name)
        target = graph.targets[name]
        for dep in target.deps + ([target.malloc] if target.malloc else []):
            visit(dep)
        order.append(target)
    visit(label)
    return order


# The bridge -----------------------------------------------------------------------------------------

def _binary_path(label):
    package, name = label[2:].split(':')
    return Path(package) / name


class Gvisor(common.Bridge):
    name = 'gvisor'
    components = ('gvisor', 'googletest', 'abseil-cpp', 'benchmark')
    staged = ('test',)
    # Its root cases make their own files, namespaces and credentials and change nothing else.
    identities = ('', 'root')

    def _tests(self, arch):
        graph = load_graph(arch)
        return graph, [test for test in graph.tests if test.allow_native]

    def _include_flags(self):
        flags = ['-I', UPSTREAM, '-I', SUPPORT]
        for library in LIBRARIES:
            for include in library.includes:
                flags += ['-isystem', library.root / include]
        return flags

    def build(self, arch, out, zig, patterns=None, jobs=None, log=print):
        out = Path(out)
        common.prepare_build(out, self.build_key(zig, arch))
        graph, tests = self._tests(arch)
        if patterns is not None:
            # Case ids are <binary>:<gtest name>; a pattern selects binaries by its first part.
            tests = [test for test in tests
                     if any(fnmatch.fnmatchcase(_binary_path(test.label).name, pattern.split(':')[0])
                            for pattern in patterns)]
        tool = common.ZigTool(zig, arch)
        compile_flags = [*tool.cxx.split(), *common.guest_flags(arch), *CXXFLAGS, *self._include_flags()]
        archives = [self._library(library, out, compile_flags, jobs, log) for library in LIBRARIES]

        # Every binary to link: the tests, and the binaries they run (data dependencies).
        binaries = []
        for test in tests:
            for label in [test.label] + (graph.targets[test.label].data if test.label in graph.targets else []):
                if graph.targets.get(label) and graph.targets[label].kind == 'cc_binary' and label not in binaries:
                    binaries.append(label)
        units = {}           # object -> (source, object, flags)

        def objects(label):
            """The objects of label and of the gVisor libraries it depends on. A target is compiled
            with the defines of everything it depends on, as Bazel propagates them."""
            found = []
            for target in closure(graph, label):
                defines = sorted({define for dep in closure(graph, target.label) for define in dep.defines})
                flags = compile_flags + [f'-D{define}' for define in defines] + target.copts
                key = hashlib.sha256('\0'.join(defines + target.copts).encode()).hexdigest()[:12]
                for source in target.srcs:
                    if source.endswith(('.cc', '.c', '.S')):
                        obj = out / 'obj/gvisor' / f'{source}.{key}.o'
                        units[obj] = (UPSTREAM / source, obj, flags)
                        found.append(obj)
            return found
        parts_of = {label: objects(label) for label in binaries}
        compiled = self._compile_all(list(units.values()), jobs, log)

        def link(label):
            parts = parts_of[label]
            missing = [obj for obj in parts if obj not in compiled]
            if missing:
                return label, 1, f'{units[missing[0]][0]} did not compile ({missing[0].with_suffix(".log")})'
            linkopts = [opt for target in closure(graph, label) for opt in target.linkopts]
            output = out / _binary_path(label)
            if output.exists():
                return label, 0, ''
            output.parent.mkdir(parents=True, exist_ok=True)
            argv = [*tool.cxx.split(), *common.guest_link_flags(arch), *parts, '-Wl,--start-group', *archives,
                    '-Wl,--end-group', *linkopts, '-o', output]
            result = subprocess.run(argv, capture_output=True, text=True, errors='replace',
                                    env=common.build_environment())
            return label, result.returncode, result.stdout + result.stderr

        with ThreadPoolExecutor(max_workers=jobs or os.cpu_count()) as pool:
            for label, status, output in pool.map(link, binaries):
                if status:
                    path = out / 'logs' / (_binary_path(label).name + '.link.log')
                    path.parent.mkdir(exist_ok=True)
                    path.write_text(output)
                    log(f'gvisor: {label} did not link ({path})')

    def _compile_all(self, units, jobs, log):
        """Compiles (source, object, flags) units that are not compiled yet. Returns the set of
        objects that exist afterwards."""
        pending = [unit for unit in units if not unit[1].exists()]

        def one(unit):
            source, obj, flags = unit
            obj.parent.mkdir(parents=True, exist_ok=True)
            result = subprocess.run([*flags, '-c', source, '-o', obj], capture_output=True, text=True,
                                    errors='replace', env=common.build_environment())
            if result.returncode:
                obj.with_suffix('.log').write_text(result.stdout + result.stderr)
            return result.returncode
        with ThreadPoolExecutor(max_workers=jobs or os.cpu_count()) as pool:
            failures = sum(1 for status in pool.map(one, pending) if status)
        if failures:
            log(f'gvisor: {failures} of {len(pending)} sources did not compile')
        return {unit[1] for unit in units if unit[1].exists()}

    def _library(self, library, out, compile_flags, jobs, log):
        """One static archive per vendored library, of every source of it that compiles."""
        archive = out / 'lib' / f'lib{library.component}.a'
        if archive.exists():
            return archive
        root = library.root
        units = [(source, out / 'obj' / library.component / (source.relative_to(root).as_posix() + '.o'),
                  compile_flags + [f'-I{root / include}' for include in library.includes]
                  + [f'-D{define}' for define in library.defines])
                 for source in library.sources(root)]
        objects = sorted(self._compile_all(units, jobs, log))
        if not objects:
            raise common.BuildError(f'gvisor: nothing of {library.component} compiled')
        archive.parent.mkdir(parents=True, exist_ok=True)
        zig = compile_flags[0]
        subprocess.run([zig, 'ar', 'rcs', archive, *objects], check=True)
        return archive

    # Cases ------------------------------------------------------------------------------------------

    def cases(self, arch, out):
        out = Path(out)
        graph, tests = self._tests(arch)
        cases = []
        for test in tests:
            binary = out / _binary_path(test.label)
            family = binary.name.removesuffix('_test')
            timeout = SIZE_TIMEOUT.get(test.size, 300.0)
            names = self._list(binary, out, arch) if binary.exists() else None
            if names is None:
                # Not built, or it cannot list its cases: one case for the whole binary, which is a
                # build-error or a crash, so the summary still shows it.
                cases.append(common.Case(f'{binary.name}:*', family, timeout, (binary.name, *test.args)))
                continue
            for name in names:
                cases.append(common.Case(f'{binary.name}:{name}', family, timeout,
                                         (binary.name, *test.args, f'--gtest_filter={name}')))
        return cases

    def _list(self, binary, out, arch):
        """The binary's gtest cases, listed once by running it on the host (only when the host can
        run it) and kept beside the build."""
        listing = out / 'lists' / f'{binary.name}.json'
        if listing.exists() and listing.stat().st_mtime >= binary.stat().st_mtime:
            return json.loads(listing.read_text())
        if os.uname().machine != arch:
            return None
        try:
            result = subprocess.run([binary, '--gtest_list_tests'], capture_output=True, timeout=LIST_TIMEOUT,
                                    env={'PATH': '/usr/bin:/bin', 'TEST_TMPDIR': '/tmp'}, cwd='/')
        except (OSError, subprocess.TimeoutExpired):
            return None
        if result.returncode:
            return None
        names, suite = [], None
        for line in result.stdout.decode('utf-8', errors='replace').splitlines():
            if not line.strip():
                continue
            if not line.startswith(' '):
                suite = line.split('#')[0].strip()
            elif suite:
                names.append(suite + line.split('#')[0].strip())
        common.write_json(listing, names)
        return names

    def binary(self, case, out):
        return Path(out) / 'test/syscalls/linux' / case.argv[0]

    def invocation(self, case, guest, timeout_multiplier):
        return common.Invocation(
            argv=[f'{guest.build}/test/syscalls/linux/{case.argv[0]}', *case.argv[1:], '--gtest_color=no'],
            env={'PATH': '/usr/bin:/bin', 'TEST_TMPDIR': guest.scratch, 'TMPDIR': guest.scratch,
                 'HOME': guest.scratch, 'RUNFILES_DIR': guest.build, 'TEST_SRCDIR': guest.build,
                 'LC_ALL': 'C'})

    def batch_key(self, case):
        # The cases of one binary run as one gtest process, as a Bazel shard runs them.
        return case.argv[:-1] if case.argv[-1].startswith('--gtest_filter=') else None

    def batch_invocation(self, cases, guest, timeout_multiplier):
        names = ':'.join(case.argv[-1].removeprefix('--gtest_filter=') for case in cases)
        single = self.invocation(cases[0], guest, timeout_multiplier)
        return common.Invocation([*single.argv[:-2], f'--gtest_filter={names}', single.argv[-1]], single.env)

    def split(self, cases, completed):
        lines = completed.stdout.splitlines(keepends=True)
        found, start = {}, {}
        for index, line in enumerate(lines):
            marker = GTEST_MARKER.match(line.decode('utf-8', errors='replace'))
            if not marker:
                continue
            kind, name = marker.groups()
            if kind == 'RUN':
                start[name] = index
            elif name in start:
                found[name] = (b''.join(lines[start.pop(name):index + 1]), kind)
        parts = {}
        for case in cases:
            name = case.argv[-1].removeprefix('--gtest_filter=')
            if name in found:
                segment, kind = found[name]
                parts[case.id] = common.Completed(0 if kind != 'FAILED' else 1, None, False, segment, b'',
                                                  completed.duration / len(cases))
        return parts

    # Results ----------------------------------------------------------------------------------------

    def result(self, case, completed):
        text = completed.stdout.decode('utf-8', errors='replace')
        detail = {'passed': len(re.findall(r'^\[       OK \] ', text, re.M)),
                  'failed': len(re.findall(r'^\[  FAILED  \] \S+\.\S+?(?:,| \(|$)', text, re.M)),
                  'skipped': len(re.findall(r'^\[  SKIPPED \] \S+\.\S+?(?:,| \(|$)', text, re.M))}
        message = _first_failure(text)
        signature = common.normalise(TEMP_NAME.sub('gvisor_test_temp_N_N', message)) if message else ''
        errnos = common.errno_names(message) if message else ()
        call = common.failing_call(message)
        if completed.timed_out:
            return common.CaseResult('timeout', signature or 'timeout', errnos, detail, call)
        if completed.signal is not None:
            return common.CaseResult('crash', signature or f'signal {completed.signal}', errnos, detail, call)
        if detail['failed']:
            return common.CaseResult('fail', signature, errnos, detail, call)
        if completed.exit_status != 0:
            return common.CaseResult('crash', signature or f'exit {completed.exit_status}', errnos, detail, call)
        if detail['skipped'] and not detail['passed']:
            return common.CaseResult('unsupported', signature, (), detail)
        if detail['passed']:
            return common.CaseResult('pass', '', (), detail)
        return common.CaseResult('crash', 'no test ran', (), detail)


def _first_failure(text):
    """The first failure googletest printed: the lines after 'file:line: Failure', or a skip
    reason, without the source location."""
    match = re.search(r'^\S+:\d+: (?:Failure|Skipped)\n((?:(?!\[ ).*\n){1,6})', text, re.M)
    if match:
        return ' '.join(line.strip() for line in match.group(1).splitlines() if line.strip())
    match = re.search(r'^(?:Check failed|F\d{4}|.*FATAL.*)(.*)$', text, re.M)
    return match.group(0) if match else ''


BRIDGE = Gvisor()
