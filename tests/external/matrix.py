"""The compatibility matrix: cells, scheduling, differential verdicts, expectations, result JSON.

tests/elf-runtime/suite.py --suite SUITE runs this (README.md, section 4):

    python3 tests/elf-runtime/suite.py --suite ltp --cell x86_64-linux-worker-shadow \\
        [--cell ...] [--work DIR] [--subset smoke] [--case 'mmap*'] [--jobs N] [--repeat N] \\
        [--update-expectations] [--oracle results/ltp/x86_64-linux-native.json]

The linux-native cell of each architecture is the oracle and runs first, whether or not it is
named: a case that does not pass natively is invalid in that run. Its results are cached in the
work directory, keyed by the case's binary, its arguments, the kernel release and the uid. A
cell's results so far are journaled there too, so a stopped run resumes (README.md, Phase 2 notes).

    python3 tests/external/matrix.py summary RESULTS_DIR OUT_DIR

writes summary.json and summary.md from the result files of every suite and cell.

    python3 tests/external/matrix.py oracle RESULTS_DIR/<suite>/<arch>-linux-native.json

writes the committed oracle, <suite>/oracle/<arch>.txt, from a native result file.

Exit status: 0 everything as expected, 1 a regression, an unexpected pass or a stale expectation,
2 a setup error.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import datetime
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

EXTERNAL = Path(__file__).resolve().parent
REPOSITORY = EXTERNAL.parents[1]
sys.path.insert(0, str(EXTERNAL))
sys.path.insert(0, str(REPOSITORY / 'tests/elf-runtime'))
import backends  # noqa: E402
import bridge as common  # noqa: E402
import expectations  # noqa: E402
sys.path.insert(0, str(REPOSITORY / 'tests/flaky'))
import flaky  # noqa: E402

RESULT_FORMAT = 'vmia-compat-results/1'
SUMMARY_FORMAT = 'vmia-compat-summary/1'
# flaky-unregistered and flaky-registered: a regression that passed when it ran again alone
# (Run.rerun, runtime/refactor/50-flaky.md); tests/flaky/known.txt registers the second.
VERDICTS = ('pass', 'expected-fail', 'flaky', 'skipped', 'invalid', 'regression', 'unexpected-pass',
            'flaky-unregistered', 'flaky-registered')
ERRORS = ('regression', 'unexpected-pass', 'flaky-unregistered')
HARD_TIMEOUT_MARGIN = 30
BATCH_SIZE = 64            # cases per batch
BATCH_ARGUMENTS = 6000     # bytes of case ids per batch
BATCH_ALLOWANCE = 5        # seconds a batch may take per case whose native time is unknown
NATIVE_FACTOR = 10         # a case may take this many times its native duration ...
NATIVE_FLOOR = 30          # ... plus this many seconds, when that is less than its own timeout
LOG_LIMIT = 64 * 1024
DEFAULT_CELLS = ('x86_64-linux-native', 'x86_64-linux-worker-shadow', 'x86_64-windows-wine-shadow')


class SetupError(Exception):
    pass


def now():
    return datetime.datetime.now(datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def safe_name(case_id):
    return case_id.replace('/', '_').replace(':', '__').replace('*', '_all_')


def read_patterns(path):
    return [line.split('#', 1)[0].strip() for line in path.read_text().splitlines()
            if line.split('#', 1)[0].strip()]


def select(cases, selections):
    """The cases that match some pattern of every selection."""
    return [case for case in cases
            if all(any(fnmatch.fnmatchcase(case.id, pattern) for pattern in patterns) for patterns in selections)]


def runtime_identity():
    def git(*args):
        result = subprocess.run(['git', '-C', REPOSITORY, *args], capture_output=True, text=True)
        return result.stdout.strip()
    return {'commit': git('rev-parse', 'HEAD'), 'dirty': bool(git('status', '--porcelain', '--', 'runtime'))}


def components(bridge):
    found = {}
    for name in bridge.components:
        fields = {}
        for line in (EXTERNAL / name / 'UPSTREAM.txt').read_text().splitlines():
            key, _, value = line.partition(' ')
            if key in ('version', 'commit', 'tree'):
                fields[key] = value.strip()
        found[name] = fields
    return found


def open_to_all(path):
    """path's mode, whatever the runner's umask (a runner's service may set 0077): a directory
    0755, a file readable by all, and executable by all when executable by anyone. The tree's
    modes are what the oracle was recorded with (umask 022), and a case that drops to another
    user must still look up, read and execute what it was given; chmod, not os.umask, since the
    stage is built and used from threads. A mode that already is so is left alone: the stage's
    build files are hard links to the suite's build output (bridge.link_file), which umask 022
    made so, and that output may belong to another user. One that is not, and that this user may
    not change, becomes a copy of its own (shutil.copy2) before the chmod."""
    mode = path.stat().st_mode & 0o7777
    if path.is_dir():
        wanted = 0o755
    else:
        wanted = mode | 0o444 | (0o111 if mode & 0o111 else 0)
    if mode == wanted:
        return
    try:
        path.chmod(wanted)
    except PermissionError:
        if path.is_dir():
            raise
        copy = path.with_name(path.name + '.copy')
        shutil.copy2(path, copy)
        copy.chmod(wanted)
        os.replace(copy, path)


class Stage:
    """The run root R: the build, read-only to the guest, and one scratch directory per case, in a
    directory every guest user can reach (the work directory need not be). Every directory of it
    is 0755 and every file readable by all (open_to_all), whatever the runner's umask."""
    active = set()

    def __init__(self, bridge, out, user):
        base = os.environ.get('VMIA_EXTERNAL_TMP', '/tmp')
        self.root = Path(tempfile.mkdtemp(prefix=f'vmia-{bridge.name}-', dir=base))
        self.root.chmod(0o755)
        self.user = user
        self.counter = 0
        self.lock = threading.Lock()
        for top in bridge.staged:
            source = Path(out) / top
            for path in source.rglob('*'):
                target = self.root / 'build' / path.relative_to(out)
                if path.is_dir():
                    target.mkdir(parents=True, exist_ok=True)
                elif path.is_file():
                    target.parent.mkdir(parents=True, exist_ok=True)
                    common.link_file(path, target)
        (self.root / 'build').mkdir(exist_ok=True)
        for path in [self.root / 'build', *(self.root / 'build').rglob('*')]:
            if not path.is_symlink():
                open_to_all(path)
        (self.root / 'cases').mkdir()
        open_to_all(self.root / 'cases')
        Stage.active.add(self)

    def scratch(self, cell):
        with self.lock:
            self.counter += 1
            number = self.counter
        path = self.root / 'cases' / cell.id / str(number)
        path.mkdir(parents=True)
        open_to_all(path.parent)
        open_to_all(path)
        # It belongs to the host user the cell's processes run as: root for the native cell of the
        # root identity (a case that drops CAP_DAC_OVERRIDE still writes in its own directory, as in
        # gVisor's own runs), the unprivileged user for every other cell, the worker's included,
        # whose guest sees the directory as its standard user's (--user).
        native_root = cell.backend == 'linux-native' and cell.identity == 'root'
        if self.user is not None and not native_root:
            os.chown(path, self.user, self.user)
        return path

    def remove(self):
        Stage.active.discard(self)
        shutil.rmtree(self.root, ignore_errors=True)


def runtime_digest():
    """What the runtime under test is: the commit and any change to runtime/ on top of it."""
    def git(*args):
        return subprocess.run(['git', '-C', REPOSITORY, *args], capture_output=True).stdout
    return hashlib.sha256(git('rev-parse', 'HEAD') + git('diff', 'HEAD', '--', 'runtime')
                          + git('status', '--porcelain', '--untracked-files=all', '--', 'runtime')).hexdigest()


class CaseKeys:
    """A case's key: what it runs (the binary's digest and the invocation the bridge gives it, in a
    fixed layout), where (the kernel release, the uid), and whatever context the caller adds."""

    def __init__(self, bridge, out, *context):
        self.bridge = bridge
        self.out = out
        self.context = [platform.release(), backends.drop_privileges() or os.geteuid(), *context]
        self.digests = {}

    def __call__(self, case):
        binary = self.bridge.binary(case, self.out)
        if binary not in self.digests:
            self.digests[binary] = hashlib.sha256(binary.read_bytes()).hexdigest() if binary.is_file() else ''
        invocation = self.bridge.invocation(case, common.GuestLayout('/R/build', '/R/case'), 1)
        return hashlib.sha256(json.dumps([self.digests[binary], invocation.argv, invocation.env,
                                          *self.context]).encode()).hexdigest()


class RecordLog:
    """Case records by key, appended a line at a time as cases finish, so a run that is stopped
    (killed, its machine restarted) loses at most the cases it was running. The native cache is
    one, kept across runs; each cell's run has one (its journal), removed when the cell finishes,
    so a run of the same cell resumes where the stopped one was. A key covers what makes a record
    stale (CaseKeys), so a record that is found is one this run would have made."""

    def __init__(self, path):
        self.path = path
        self.entries = {}
        self.lock = threading.Lock()
        if path.is_file():
            for line in path.read_text().splitlines():
                try:
                    key, record = json.loads(line)
                except ValueError:
                    continue  # the line being written when the run stopped
                self.entries[key] = record
        # Rewritten without the lines that are gone or superseded, then appended to.
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary = path.with_suffix(path.suffix + '.tmp')
        temporary.write_text(''.join(json.dumps([key, record]) + '\n' for key, record in self.entries.items()))
        temporary.replace(path)
        self.handle = path.open('a')

    def get(self, key):
        return self.entries.get(key)

    def add(self, items):
        """Records [(key, record)], written through before this returns."""
        with self.lock:
            for key, record in items:
                self.entries[key] = record
                self.handle.write(json.dumps([key, record]) + '\n')
            self.handle.flush()
            os.fsync(self.handle.fileno())

    def close(self, remove=False):
        self.handle.close()
        if remove:
            self.path.unlink(missing_ok=True)


def layout(backend, stage, scratch):
    guest_root = backend.guest_root(stage.root)
    return common.GuestLayout(f'{guest_root}/build', f'{guest_root}/{scratch.relative_to(stage.root)}')


def time_limit(cases, natives, multiplier):
    """Seconds a case, or a batch of cases, may run. A case has its own timeout; once its native
    duration is known, a cell gives it at most NATIVE_FACTOR times that plus NATIVE_FLOOR, so a case
    that hangs costs seconds, not the minutes a slow upstream test may need. A batch gets the sum
    of its cases' shares, and a batch that runs out reruns its undecided cases alone."""
    def share(case, alone):
        if case.id in natives:
            return min(case.timeout, NATIVE_FACTOR * natives[case.id] + (NATIVE_FLOOR if alone else 0))
        return case.timeout if alone else BATCH_ALLOWANCE
    if len(cases) == 1:
        seconds = share(cases[0], True)
    else:
        seconds = NATIVE_FLOOR + sum(share(case, False) for case in cases)
    return seconds * multiplier + HARD_TIMEOUT_MARGIN


def judge_completed(bridge, case, completed):
    """The suite's result for a case, or crash when the runner stopped it for a limit."""
    if completed.stopped:
        return common.CaseResult('crash', f'runner: {completed.stopped}')
    return bridge.result(case, completed)


def run_case(bridge, backend, stage, case, multiplier, natives):
    """Runs one case alone. Returns (Completed, CaseResult)."""
    scratch = stage.scratch(backend.cell)
    invocation = bridge.invocation(case, layout(backend, stage, scratch), multiplier)
    fields = backends.execute(backend.launch(stage.root, invocation), scratch,
                              time_limit([case], natives, multiplier))
    completed = common.Completed(**fields)
    result = judge_completed(bridge, case, completed)
    if result.status == 'pass':
        shutil.rmtree(scratch, ignore_errors=True)
    return completed, result


def run_batch(bridge, backend, stage, cases, multiplier, natives):
    """Runs cases, in one process when there are several (Bridge.batch_key), and each case the
    batch's output leaves undecided alone. Returns {case id: (Completed, CaseResult)}."""
    if len(cases) == 1:
        return {cases[0].id: run_case(bridge, backend, stage, cases[0], multiplier, natives)}
    scratch = stage.scratch(backend.cell)
    invocation = bridge.batch_invocation(cases, layout(backend, stage, scratch), multiplier)
    fields = backends.execute(backend.launch(stage.root, invocation), scratch,
                              time_limit(cases, natives, multiplier))
    # A batch the runner stopped decides nothing: each case runs again alone.
    parts = {} if fields['stopped'] else bridge.split(cases, common.Completed(**fields))
    outcomes = {}
    for case in cases:
        if case.id in parts:
            outcomes[case.id] = (parts[case.id], judge_completed(bridge, case, parts[case.id]))
        else:
            outcomes[case.id] = run_case(bridge, backend, stage, case, multiplier, natives)
    if all(result.status == 'pass' for _, result in outcomes.values()):
        shutil.rmtree(scratch, ignore_errors=True)
    return outcomes


def batches(bridge, cases):
    """Cases in runnable groups: those with one batch key together, up to BATCH_SIZE cases and
    BATCH_ARGUMENTS bytes of case ids (a Windows command line is short)."""
    groups, open_groups = [], {}
    for case in cases:
        key = None if case.exclusive else bridge.batch_key(case)
        group = open_groups.get(key) if key is not None else None
        if group is None or len(group) >= BATCH_SIZE or sum(len(c.id) for c in group) + len(case.id) > BATCH_ARGUMENTS:
            group = []
            groups.append(group)
            if key is not None:
                open_groups[key] = group
        group.append(case)
    return groups


# The committed oracle ------------------------------------------------------------------------------
# tests/external/<suite>/oracle/<arch>.txt: the native results of the last baseline, for hosts that
# cannot run the oracle (macOS, Windows) and for --oracle committed. A line per case that does not
# pass natively, or that takes ORACLE_SLOW seconds or more: '<status> <seconds> <case id>'. Every
# other case passed in under ORACLE_SLOW seconds. A local native run, when the host can do one, is
# still the oracle by default: the host kernel decides some cases.

ORACLE_SLOW = 2.0


def oracle_path(suite, arch, identity=''):
    """<arch>.txt, or <arch>+root.txt for the cells whose guests are root."""
    return EXTERNAL / suite / 'oracle' / (f'{arch}+{identity}.txt' if identity else f'{arch}.txt')


def write_oracle(path, records, uid):
    lines = [f'# Native results of {path.parent.parent.name} on {path.stem} (tests/external/matrix.py, "The committed',
             f'# oracle"), {platform.system()} {platform.release()}, uid {uid}.',
             f'# Cases not listed passed in under {ORACLE_SLOW:g} s. Rewritten by suite.py --update-expectations.']
    for record in sorted(records, key=lambda record: record['id']):
        if record['status'] != 'pass' or record.get('duration', 0.0) >= ORACLE_SLOW:
            lines.append(f'{record["status"]} {record.get("duration", 0.0):.1f} {record["id"]}')
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(lines) + '\n')


def read_oracle(path, cases):
    if not path.is_file():
        raise SetupError(f'no committed native results ({path.relative_to(REPOSITORY)})')
    listed = {}
    for line in path.read_text().splitlines():
        if line.strip() and not line.startswith('#'):
            status, seconds, case_id = line.split(' ', 2)
            listed[case_id] = {'status': status, 'duration': float(seconds)}
    return {case.id: {'id': case.id, 'family': case.family, **listed.get(case.id, {'status': 'pass', 'duration': ORACLE_SLOW})}
            for case in cases}


def judge(status, native, entry):
    """The verdict for a cell's result, given the native one and the expectation entry."""
    if native != 'pass':
        return 'invalid'
    if entry and entry.status == 'skip':
        return 'skipped'
    if entry and entry.status == 'flaky':
        return 'flaky'
    if entry and entry.status == 'fail':
        return 'unexpected-pass' if status == 'pass' else 'expected-fail'
    return 'pass' if status == 'pass' else 'regression'


class Run:
    def __init__(self, args, log):
        self.args = args
        self.log = log
        self.bridge = common.load_bridge(args.suite)
        self.work = Path(args.work).resolve()
        self.results_dir = Path(args.results).resolve() if args.results else self.work / 'results'
        # A case runs when it matches the subset (if any) and a --case pattern (if any).
        self.selections = []
        if args.subset:
            self.selections.append(read_patterns(EXTERNAL / args.suite / 'subsets' / f'{args.subset}.txt'))
        if args.case:
            self.selections.append(list(args.case))
        # The bridge builds what the narrowest selection names.
        self.patterns = min(self.selections, key=len) if self.selections else None
        self.filtered = bool(self.selections)

    def cells(self):
        cells = [backends.Cell.parse(text) for text in (self.args.cell or DEFAULT_CELLS)]
        for cell in cells:
            if cell.identity not in self.bridge.identities:
                raise SetupError(f'{cell.id}: {self.bridge.name} does not run as {cell.identity} (README, "Identities")')
        # Each architecture and identity has its oracle: the native cell of that identity.
        for arch, identity in sorted({(cell.arch, cell.identity) for cell in cells}):
            native = backends.Cell(arch, 'linux-native', identity=identity)
            if native not in cells and not self.args.oracle:
                cells.insert(0, native)
        # The oracle first.
        return sorted(cells, key=lambda cell: cell.backend != 'linux-native')

    def execute(self):
        exit_status = 0
        # This run's reruns only (Run.rerun): the work directory is kept between runs.
        (self.results_dir / self.bridge.name / flaky.RECORDS).unlink(missing_ok=True)
        cells = self.cells()
        for arch in sorted({cell.arch for cell in cells}):
            arch_cells = [cell for cell in cells if cell.arch == arch]
            exit_status = max(exit_status, self.run_arch(arch, arch_cells))
        return exit_status

    def build(self, arch):
        out = self.work / 'build' / self.bridge.name / arch
        started = time.monotonic()
        build_log = self.work / 'build' / f'{self.bridge.name}-{arch}.log'
        build_log.parent.mkdir(parents=True, exist_ok=True)
        with build_log.open('a') as handle:
            def note(message):
                handle.write(message + '\n')
            self.bridge.build(arch, out, self.args.zig, self.patterns, self.args.jobs, note)
        self.log(f'{self.bridge.name}: built for {arch} in {time.monotonic() - started:.0f} s ({out})')
        return out

    def run_arch(self, arch, cells):
        try:
            out = self.build(arch)
        except common.BuildError as error:
            raise SetupError(str(error)) from None
        if self.args.build_only:
            return 0
        all_cases = self.bridge.cases(arch, out)
        cases = select(all_cases, self.selections)
        if not cases:
            raise SetupError(f'no {self.bridge.name} case matches the selection')
        self.log(f'{self.bridge.name}: {len(cases)} cases for {arch}')

        user = backends.drop_privileges()
        stage = Stage(self.bridge, out, user)
        exit_status = 0
        try:
            for identity in sorted({cell.identity for cell in cells}):
                same = [cell for cell in cells if cell.identity == identity]
                native = self.oracle(arch, identity, cases, out, stage, same)
                for cell in same:
                    if cell.backend == 'linux-native':
                        continue
                    exit_status = max(exit_status, self.run_cell(cell, cases, all_cases, out, stage, native))
        finally:
            stage.remove()
        return exit_status

    def oracle(self, arch, identity, cases, out, stage, cells):
        """Native results {case id: record} for the guests of `identity`, from --oracle, the cache,
        or a run."""
        committed = oracle_path(self.bridge.name, arch, identity)
        if self.args.oracle == 'committed':
            return read_oracle(committed, cases)
        if self.args.oracle:
            report = json.loads(Path(self.args.oracle).read_text())
            return {record['id']: record for record in report['cases']}
        cell = next((cell for cell in cells if cell.backend == 'linux-native'),
                    backends.Cell(arch, 'linux-native', identity=identity))
        backend = backends.backend_for(cell, self.work, self.args.zig, self.log)
        try:
            backend.available()
        except backends.BackendUnavailable as error:
            if not committed.is_file():
                raise SetupError(f'{error}; give the native results with --oracle') from None
            self.log(f'{error}; the native results are the committed ones ({committed.relative_to(REPOSITORY)})')
            return read_oracle(committed, cases)
        backend.prepare(stage.root)
        suffix = f'+{identity}' if identity else ''
        cache = RecordLog(self.work / 'native' / f'{self.bridge.name}-{arch}{suffix}.jsonl')
        try:
            records = self.run_logged(backend, stage, out, cases, cache,
                                      CaseKeys(self.bridge, out, *([identity] if identity else [])), 'cached')
        finally:
            cache.close()
        for record in records.values():
            record['native'] = record['status']
            record['verdict'] = 'pass' if record['status'] == 'pass' else 'invalid'
        self.write(cell, backend, [records[case.id] for case in cases], 0)
        if self.args.update_expectations and not self.filtered:
            write_oracle(committed, records.values(), 0 if identity else backends.drop_privileges() or os.geteuid())
            self.log(f'{cell.id}: {committed.relative_to(REPOSITORY)} rewritten')
        return records

    def run_logged(self, backend, stage, out, cases, records_log, keys, found, natives=None):
        """The records of cases {case id: record}: those records_log has under their keys, and
        the rest run (run_cases), each batch added to records_log as it finishes."""
        records, pending = {}, {}
        for case in cases:
            key = keys(case)
            record = records_log.get(key)
            if record:
                records[case.id] = record
            else:
                pending[case.id] = key
        if pending and records:
            self.log(f'{backend.cell.id}: running {len(pending)} cases ({len(records)} {found})')
        records.update(self.run_cases(
            backend, stage, out, [case for case in cases if case.id in pending], natives,
            lambda group: records_log.add([(pending[record['id']], record) for record in group])))
        return records

    def run_cases(self, backend, stage, out, cases, natives=None, finished=None):
        """Runs cases on a backend, judging nothing. natives maps case ids to their native
        durations, which bound how long they may run (time_limit); finished, if given, is called
        with the records of each batch as it finishes. Returns {case id: record}."""
        natives = natives or {}
        multiplier = backend.timeout_multiplier
        records = {}
        log_dir = self.results_dir / self.bridge.name / 'logs' / backend.cell.id
        done = [0]

        def record_of(case, completed, attempts, result):
            record = {'id': case.id, 'family': case.family,
                      'status': next((status for status in attempts if status != 'pass'), 'pass'),
                      'duration': round(completed.duration, 3)}
            if self.args.repeat > 1:
                record['attempts'] = attempts
            if record['status'] != 'pass':
                record.update(exit_status=completed.exit_status, signal=completed.signal,
                              signature=result.signature, errnos=list(result.errnos), call=result.call,
                              detail=result.detail)
                path = log_dir / f'{safe_name(case.id)}.txt'
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'--- argv: ' + ' '.join(case.argv).encode() + b'\n--- stdout\n'
                                 + completed.stdout[:LOG_LIMIT] + b'\n--- stderr\n' + completed.stderr[:LOG_LIMIT]
                                 + (b'\n--- at the timeout\n' + completed.state.encode() if completed.state else b''))
                record['log'] = str(path.relative_to(self.results_dir / self.bridge.name))
            return record

        def one(group):
            built = [case for case in group if self.bridge.binary(case, out).is_file()]
            records = [{'id': case.id, 'family': case.family, 'status': 'build-error', 'duration': 0.0,
                        'signature': 'not built'} for case in group if case not in built]
            attempts = {case.id: [] for case in built}
            for _ in range(self.args.repeat if built else 0):
                outcomes = run_batch(self.bridge, backend, stage, built, multiplier, natives)
                for case in built:
                    attempts[case.id].append(outcomes[case.id])
            for case in built:
                completed, result = next((outcome for outcome in attempts[case.id] if outcome[1].status != 'pass'),
                                         attempts[case.id][-1])
                records.append(record_of(case, completed, [outcome[1].status for outcome in attempts[case.id]],
                                         result))
            if finished:
                finished(records)
            before = done[0] // 200
            done[0] += len(group)
            if done[0] // 200 != before:
                self.log(f'{backend.cell.id}: {done[0]}/{len(cases)}')
            return records

        groups = batches(self.bridge, cases)
        ordinary = [group for group in groups if not any(case.exclusive for case in group)]
        exclusive = [group for group in groups if group not in ordinary]
        with ThreadPoolExecutor(max_workers=self.args.jobs or os.cpu_count()) as pool:
            for group_records in pool.map(one, ordinary):
                records.update((record['id'], record) for record in group_records)
        for group in exclusive:
            records.update((record['id'], record) for record in one(group))
        return records

    def run_cell(self, cell, cases, all_cases, out, stage, native):
        backend = backends.backend_for(cell, self.work, self.args.zig, self.log)
        try:
            backend.available()
        except backends.BackendUnavailable as error:
            self.log(f'{cell.id}: skipped ({error})')
            return 0
        path = EXTERNAL / self.bridge.name / 'expectations' / f'{cell.id}.txt'
        if not path.exists() and not self.args.update_expectations:
            raise SetupError(f'{cell.id}: no {path.relative_to(REPOSITORY)}; create it with --update-expectations')
        expected = expectations.Expectations(path) if path.exists() else None
        lookup = (lambda case_id: expected.lookup(case_id)) if expected else (lambda case_id: None)
        backend.prepare(stage.root)

        def native_status(case):
            record = native.get(case.id)
            return record['status'] if record else 'missing'
        runnable = [case for case in cases if native_status(case) == 'pass'
                    and not ((entry := lookup(case.id)) and entry.status == 'skip')]
        self.log(f'{cell.id}: running {len(runnable)} of {len(cases)} cases')
        started = time.monotonic()
        journal = RecordLog(self.work / 'journal' / self.bridge.name / f'{cell.id}.jsonl')
        ran = self.run_logged(backend, stage, out, runnable, journal,
                              CaseKeys(self.bridge, out, cell.id, self.args.repeat, runtime_digest()),
                              'from the stopped run',
                              {case.id: native[case.id].get('duration', 0.0) for case in runnable})
        records = []
        for case in cases:
            entry = lookup(case.id)
            record = ran.get(case.id) or {'id': case.id, 'family': case.family, 'status': 'not-run'}
            record['native'] = native_status(case)
            record['verdict'] = judge(record['status'], record['native'], entry)
            if record['verdict'] == 'regression' and record['status'] != 'not-run' and not self.args.update_expectations:
                self.rerun(backend, stage, out, case, record, cell,
                           {case.id: native[case.id].get('duration', 0.0)} if case.id in native else {})
            if entry and entry.status != 'pass':
                record['expectation'] = entry.status
                if entry.bug:
                    record['bug'] = entry.bug
            records.append(record)

        stale = []
        if expected and not self.filtered:
            stale = expected.unmatched([case.id for case in all_cases])
        self.write(cell, backend, records, time.monotonic() - started, stale)
        with open(self.results_dir / self.bridge.name / flaky.RECORDS, 'a') as ran_records:
            ran_records.write(f'ran\t{self.bridge.name}\t{cell.id}\n')
        journal.close(remove=True)
        problems =[record for record in records if record['verdict'] in ERRORS]
        if self.args.update_expectations:
            verdicts = {record['id']: record['verdict'] for record in records}
            signatures = {record['id']: record.get('signature', '') or record['status'] for record in records}
            removed, added = expectations.update(path, verdicts, signatures, [case.id for case in cases],
                                                 every_case=None if self.filtered else [case.id for case in all_cases])
            self.log(f'{cell.id}: {path.relative_to(REPOSITORY)}: {added} entries added, {removed} removed')
            return 0
        for record in [record for record in records if record['verdict'] == 'flaky-registered'] + problems[:40]:
            self.log(f'  {record["verdict"]}: {record["id"]} ({record["status"]}) {record.get("signature", "")}')
        if len(problems) > 40:
            self.log(f'  ... and {len(problems) - 40} more')
        for entry in stale:
            self.log(f'  stale-expectation: {entry.where()}: {entry.pattern} matches no case')
        return 1 if problems or stale else 0

    def rerun(self, backend, stage, out, case, record, cell, natives):
        """A regression runs again alone, up to flaky.RERUNS times: when one passes, it is a flake
        (flaky-unregistered, an error, or flaky-registered when tests/flaky/known.txt names it, this
        cell and a signature every failed attempt's log matches); else the regression stands. Each
        failed attempt's log is kept as NAME.attemptN.txt, and the case is a line of
        flaky-records.tsv in the suite's results (flaky.py report)."""
        base = self.results_dir / self.bridge.name
        base.mkdir(parents=True, exist_ok=True)
        logs = []

        def keep(attempt, number):
            if 'log' in attempt and (base / attempt['log']).is_file():
                path = base / attempt['log']
                kept = path.with_name(f'{path.stem}.attempt{number}.txt')
                path.replace(kept)
                logs.append(kept)
        keep(record, 1)
        if logs:
            record['log'] = str(logs[0].relative_to(base))
        attempts = ['fail']
        for number in range(2, 2 + flaky.RERUNS):
            again = self.run_cases(backend, stage, out, [case], natives)[case.id]
            if again['status'] == 'pass':
                attempts.append('pass')
                break
            attempts.append('fail')
            keep(again, number)
        record['reruns'] = attempts
        entry = None
        if attempts[-1] == 'pass':
            entry = flaky.lookup(flaky.load(), self.bridge.name, case.id, cell.id,
                                 [path.read_text(errors='replace') for path in logs])
            record['verdict'] = 'flaky-registered' if entry else 'flaky-unregistered'
            if entry:
                record['flaky_entry'] = entry.where()
        verdict = {'flaky-registered': 'flaky-registered', 'flaky-unregistered': 'flaky'}.get(record['verdict'], 'fail')
        reproduce = (f"python3 tests/elf-runtime/suite.py --suite {self.bridge.name} --cell {cell.id} "
                     f"--case '{case.id}' --repeat 10 --work OUT")
        with open(base / flaky.RECORDS, 'a') as records:
            records.write('\t'.join(['case', self.bridge.name, case.id, cell.id, verdict, ','.join(attempts),
                                      f'{entry.path}:{entry.line}' if entry else '',
                                      ' '.join(str(path) for path in logs), reproduce]) + '\n')
        self.log(f'  {case.id}: attempts {",".join(attempts)}: {record["verdict"]}'
                 + (f' ({entry.where()})' if entry else ''))

    def write(self, cell, backend, records, duration, stale=()):
        counts = {verdict: 0 for verdict in VERDICTS}
        for record in records:
            counts[record['verdict']] += 1
        summary = {'cases': len(records), 'valid': len(records) - counts['invalid'], **counts,
                   'stale-expectation': len(stale)}
        report = {
            'format': RESULT_FORMAT, 'suite': self.bridge.name, 'components': components(self.bridge),
            'cell': {'id': cell.id, 'arch': cell.arch, 'backend': cell.backend, 'engine': cell.engine,
                     'cpu': cell.cpu, 'identity': cell.identity, 'timeout_multiplier': backend.timeout_multiplier},
            'runtime': runtime_identity(),
            'host': {'system': f'{platform.system()} {platform.release()} {platform.machine()}',
                     'page_size': os.sysconf('SC_PAGE_SIZE'), 'cpus': os.cpu_count()},
            'selection': self.selections, 'started': now(), 'duration': round(duration, 1),
            'cases': records, 'summary': summary,
            'stale_expectations': [f'{entry.where()}: {entry.pattern}' for entry in stale],
        }
        common.write_json(self.results_dir / self.bridge.name / f'{cell.id}.json', report)
        valid = summary['valid']
        self.log(f'{cell.id}: {counts["pass"]}/{valid} valid cases pass, {counts["expected-fail"]} expected '
                 f'failures, {counts["regression"]} regressions, {counts["unexpected-pass"]} unexpected passes, '
                 f'{counts["skipped"]} skipped, {counts["invalid"]} invalid')
        return summary


# Summary --------------------------------------------------------------------------------------------

def summarize(results_dir, out_dir, top=20):
    """summary.json and summary.md from every result file under results_dir."""
    results_dir, out_dir = Path(results_dir), Path(out_dir)
    suites, clusters = {}, {}
    for path in sorted(results_dir.glob('*/*.json')):
        report = json.loads(path.read_text())
        if report.get('format') != RESULT_FORMAT:
            continue
        suite = suites.setdefault(report['suite'], {
            'components': {name: fields.get('version', '') for name, fields in report['components'].items()},
            'cases': 0, 'invalid': {}, 'cells': {}})
        cell = report['cell']['id']
        if report['cell']['backend'] == 'linux-native':
            suite['cases'] = len(report['cases'])
            for record in report['cases']:
                if record['status'] != 'pass':
                    suite['invalid'][record['status']] = suite['invalid'].get(record['status'], 0) + 1
            continue
        counts = dict(report['summary'])
        counts['pass_rate'] = round(counts['pass'] / counts['valid'], 4) if counts['valid'] else 0.0
        suite['cells'][cell] = counts
        for record in report['cases']:
            if record['verdict'] not in ('expected-fail', 'regression', 'flaky') or record['status'] == 'pass':
                continue
            key = (report['suite'], record['family'], tuple(record.get('errnos', ())), record.get('signature', ''),
                   record.get('call', ''))
            cluster = clusters.setdefault(key, {'suite': key[0], 'family': key[1], 'errnos': list(key[2]),
                                                'signature': key[3], 'call': key[4],
                                                'statuses': set(), 'cells': set(), 'cases': set()})
            cluster['cells'].add(cell)
            cluster['cases'].add(record['id'])
            cluster['statuses'].add(record['status'])
    ordered = sorted(clusters.values(), key=lambda c: (-len(c['cases']) * len(c['cells']), c['suite'], c['family']))
    for cluster in ordered:
        for name in ('cells', 'cases', 'statuses'):
            cluster[name] = sorted(cluster[name])
    summary = {'format': SUMMARY_FORMAT, 'generated': now(), 'runtime': {'commit': runtime_identity()['commit']},
               'suites': suites, 'clusters': ordered,
               'by_family': _totals(ordered, lambda cluster: [cluster['family']]),
               'by_errno': _totals(ordered, lambda cluster: cluster['errnos'] or ['(none)']),
               'by_message': _totals(ordered, lambda cluster: [cluster['signature'] or '(none)']),
               'by_call': _totals(ordered, lambda cluster: [' '.join([cluster['call'] or '(none)', *cluster['errnos']])])}
    common.write_json(out_dir / 'summary.json', summary)

    lines = ['# Compatibility matrix', '', f'Generated {summary["generated"]} at {summary["runtime"]["commit"][:12]}.', '']
    for name, suite in sorted(suites.items()):
        versions = ', '.join(f'{component} {version}' for component, version in suite['components'].items())
        invalid = ', '.join(f'{count} {status}' for status, count in sorted(suite['invalid'].items())) or 'none'
        lines += [f'## {name} ({versions})', '', f'{suite["cases"]} cases; invalid natively: {invalid}.', '',
                  '| Cell | Valid | Pass | Rate | Expected fail | Regression | Unexpected pass | Skipped |',
                  '| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |']
        for cell, counts in sorted(suite['cells'].items()):
            lines.append(f'| {cell} | {counts["valid"]} | {counts["pass"]} | {counts["pass_rate"]:.1%} | '
                         f'{counts["expected-fail"]} | {counts["regression"]} | {counts["unexpected-pass"]} | '
                         f'{counts["skipped"]} |')
        lines.append('')
    lines += [f'## The {top} largest failure clusters', '',
              '| Suite | Family | Errnos | Cases | Cells | Signature |', '| --- | --- | --- | ---: | --- | --- |']
    for cluster in ordered[:top]:
        signature = cluster['signature'].replace('|', '\\|')[:140]
        lines.append(f'| {cluster["suite"]} | {cluster["family"]} | {" ".join(cluster["errnos"])} | '
                     f'{len(cluster["cases"])} | {", ".join(cluster["cells"])} | {signature} |')
    for title, totals in (('message', summary['by_message']), ('call', summary['by_call']),
                          ('syscall family', summary['by_family']), ('errno', summary['by_errno'])):
        lines += ['', f'## Failures by {title}', '', f'| Suite | {title.capitalize()} | Cases | Failures (case × cell) |',
                  '| --- | --- | ---: | ---: |']
        for row in totals[:top]:
            key = row['key'][:140].replace('|', '\\|')
            lines.append(f'| {row["suite"]} | {key} | {row["cases"]} | {row["failures"]} |')
    (out_dir / 'summary.md').write_text('\n'.join(lines) + '\n')
    return summary


def _totals(clusters, keys_of):
    """Failing cases grouped by one key of their clusters (the syscall family, or each errno named):
    how many distinct cases, and how many case and cell pairs, largest first."""
    groups = {}
    for cluster in clusters:
        for key in keys_of(cluster):
            group = groups.setdefault((cluster['suite'], key), {'cases': set(), 'failures': 0})
            group['cases'].update(cluster['cases'])
            group['failures'] += len(cluster['cases']) * len(cluster['cells'])
    rows = [{'suite': suite, 'key': key, 'cases': len(group['cases']), 'failures': group['failures']}
            for (suite, key), group in groups.items()]
    return sorted(rows, key=lambda row: (-row['failures'], row['suite'], row['key']))


# Command line ---------------------------------------------------------------------------------------

def parser():
    result = argparse.ArgumentParser(prog='suite.py --suite', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    result.add_argument('--suite', required=True, choices=common.suites())
    result.add_argument('--cell', action='append',
                        help=f'a cell to run (repeatable); default: {", ".join(DEFAULT_CELLS)}')
    result.add_argument('--work', default='work/external', help='build, cache and result directory')
    result.add_argument('--results', help='result directory (default: WORK/results)')
    result.add_argument('--subset', help='run the cases of <suite>/subsets/<SUBSET>.txt')
    result.add_argument('--case', action='append', help='case id pattern (repeatable)')
    result.add_argument('--jobs', type=int, default=os.cpu_count())
    result.add_argument('--repeat', type=int, default=1)
    result.add_argument('--update-expectations', action='store_true',
                        help="rewrite each cell's expectation file from this run")
    result.add_argument('--oracle', help="native results from this result JSON instead of running them, or "
                                         "'committed': those of <suite>/oracle/<arch>.txt")
    result.add_argument('--zig', default=os.environ.get('ZIG', 'zig'))
    result.add_argument('--build-only', action='store_true', help='build, and run nothing')
    return result


def log(message):
    print(message, flush=True)


def stop(number, frame):
    """A runner that is stopped takes its running cases and its run roots with it."""
    backends.kill_running()
    for stage in list(Stage.active):
        stage.remove()
    os._exit(128 + number)


def main(argv):
    if argv[:1] == ['oracle']:
        if len(argv) != 2:
            print('usage: matrix.py oracle RESULTS_DIR/<suite>/<arch>-linux-native.json', file=sys.stderr)
            return 2
        report = json.loads(Path(argv[1]).read_text())
        cell = report['cell']
        identity = cell.get('identity', '')
        write_oracle(oracle_path(report['suite'], cell['arch'], identity), report['cases'],
                     0 if identity else backends.drop_privileges() or os.geteuid())
        return 0
    if argv[:1] == ['summary']:
        if len(argv) != 3:
            print('usage: matrix.py summary RESULTS_DIR OUT_DIR', file=sys.stderr)
            return 2
        summarize(argv[1], argv[2])
        return 0
    args = parser().parse_args(argv)
    if args.repeat < 1:
        print('--repeat must be at least 1', file=sys.stderr)
        return 2
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    try:
        return Run(args, log).execute()
    except (SetupError, ValueError, OSError, expectations.ExpectationError, common.BuildError) as error:
        print(f'SETUP FAILED: {error}', file=sys.stderr)
        return 2
    finally:
        backends.kill_running()


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
