#!/usr/bin/env python3
"""Known intermittent failures: the registry (known.txt), and the report of a run's reruns
(runtime/refactor/49-flaky.md).

    python3 tests/flaky/flaky.py lint [REGISTRY]
    python3 tests/flaky/flaky.py lookup SUITE CASE CELL [LOG...]
    python3 tests/flaky/flaky.py report ROOT... [--summary FILE] [--evidence DIR] [--history FILE]
                                                [--quiet-runs N] [--registry FILE]

lint checks every entry: its fields, its signature, and that its todo file holds its text.
lookup prints the registry line of the entry that excuses CASE (whose failed attempts wrote the
LOGs) on CELL, and exits 1 when none does: what tests/flaky/flaky.sh decides, for the self-test.
report gathers every flaky-records.tsv under each ROOT (the harnesses write one in their output
directories; a ROOT that is not there has none) and prints the failures, the unregistered flakes and the registered flakes that fired,
each with its reproduction command; --summary appends the same in Markdown (GitHub's
GITHUB_STEP_SUMMARY), --evidence copies the failed attempts' logs there, and --history keeps, across
runs, how many runs of its suite each entry has not fired in: one quiet for --quiet-runs (30) is
reported as one that can be removed. report exits 0 whatever it finds: the checks decide.
"""

import argparse
import datetime
import fnmatch
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[1]
REGISTRY = HERE / 'known.txt'
RERUNS = 2  # as flaky_reruns in flaky.sh
FIELDS = ('cells', 'first', 'signature', 'reproduce', 'todo')
RECORDS = 'flaky-records.tsv'
HISTORY_FORMAT = 'vmia-flaky-history/1'
FIRST = re.compile(r'\d{4}-\d{2}(-\d{2})?( [0-9a-f]{7,40})?')


class RegistryError(ValueError):
    pass


class Entry:
    def __init__(self, pattern, reason, line, path):
        self.pattern, self.reason, self.line, self.path = pattern, reason, line, path
        self.fields = {}

    @property
    def suite(self):
        return self.pattern.partition(':')[0]

    def where(self):
        try:
            return f'{self.path.relative_to(REPOSITORY)}:{self.line}'
        except ValueError:
            return f'{self.path}:{self.line}'

    def key(self):
        """What names the entry across runs: its case and its signature, not its line."""
        return f'{self.pattern} {self.fields.get("signature", "")}'

    def names(self, suite, case, cell):
        return (fnmatch.fnmatchcase(f'{suite}:{case}', self.pattern) and
                any(fnmatch.fnmatchcase(cell, one) for one in self.fields.get('cells', '').split()))

    def matches(self, text):
        return re.search(self.fields.get('signature') or r'(?!)', text, re.M) is not None


def load(path=REGISTRY):
    path = Path(path).resolve()
    entries, entry = [], None
    if not path.is_file():
        return entries
    for number, text in enumerate(path.read_text().splitlines(), 1):
        if not text.strip() or text.startswith('#'):
            continue
        if text.startswith('flaky'):
            head, separator, reason = text.partition(' -- ')
            words = head.split()
            if len(words) != 2 or words[0] != 'flaky' or not separator or ':' not in words[1]:
                raise RegistryError(f'{path.name}:{number}: expected "flaky SUITE:CASE -- what fails"')
            entry = Entry(words[1], reason.strip(), number, path)
            entries.append(entry)
        elif text[0] in ' \t' and entry is not None:
            name, _, value = text.strip().partition(' ')
            if name not in FIELDS:
                raise RegistryError(f'{path.name}:{number}: unknown field {name!r} (fields: {", ".join(FIELDS)})')
            if name in entry.fields:
                raise RegistryError(f'{path.name}:{number}: {name} twice')
            entry.fields[name] = value.strip()
        else:
            raise RegistryError(f'{path.name}:{number}: neither an entry, a field of one nor a comment')
    return entries


def lookup(entries, suite, case, cell, texts):
    """The entry that excuses a flake of suite:case on cell whose failed attempts printed texts:
    it names them, and its signature matches every one. As flaky_lookup in flaky.sh."""
    for entry in entries:
        if entry.names(suite, case, cell) and texts and all(entry.matches(text) for text in texts):
            return entry
    return None


def lint(path):
    problems = []
    try:
        entries = load(path)
    except RegistryError as error:
        return [str(error)]
    for entry in entries:
        missing = [name for name in FIELDS if not entry.fields.get(name)]
        if missing:
            problems.append(f'{entry.where()}: no {", ".join(missing)}')
        if not entry.reason:
            problems.append(f'{entry.where()}: no reason after " -- "')
        signature = entry.fields.get('signature', '')
        try:
            re.compile(signature)
        except re.error as error:
            problems.append(f'{entry.where()}: signature: {error}')
        if re.search(r'\[\[:|\\[<>]|\t', signature):
            problems.append(f'{entry.where()}: signature: POSIX classes, \\< \\> and tabs read otherwise in Python')
        if 'first' in entry.fields and not FIRST.fullmatch(entry.fields['first']):
            problems.append(f'{entry.where()}: first: expected YYYY-MM[-DD] [COMMIT], got {entry.fields["first"]!r}')
        todo = entry.fields.get('todo', '')
        if todo:
            name, _, text = todo.partition(' ')
            file = REPOSITORY / name
            if not file.is_file():
                problems.append(f'{entry.where()}: todo: no file {name}')
            elif not text or text not in file.read_text():
                problems.append(f'{entry.where()}: todo: {name} does not hold {text!r}')
    return problems


# Reports --------------------------------------------------------------------------------------------

def records(roots):
    """(cases, ran) of every flaky-records.tsv under roots: cases are dicts, ran (suite, cell) pairs."""
    cases, ran = [], set()
    paths = sorted({path for root in roots if Path(root).is_dir() for path in Path(root).rglob(RECORDS)})
    for path in paths:
        for text in path.read_text(errors='replace').splitlines():
            fields = text.split('\t')
            if fields[0] == 'ran' and len(fields) == 3:
                ran.add((fields[1], fields[2]))
            elif fields[0] == 'case' and len(fields) == 9:
                cases.append(dict(zip(('suite', 'case', 'cell', 'verdict', 'attempts', 'entry', 'logs', 'reproduce'),
                                      fields[1:]), records=str(path)))
    return cases, ran


def tail(path, lines=15):
    try:
        return Path(path).read_text(errors='replace').splitlines()[-lines:]
    except OSError:
        return [f'({path}: not there)']


def guess_signature(path):
    """A line of the failed output a registry entry could start from."""
    try:
        text = Path(path).read_text(errors='replace').splitlines()
    except OSError:
        return ''
    for line in text:
        if re.search(r'\b(FAIL|FAILED|fault|error|hung|Assertion)\b', line) and not line.startswith('--- '):
            return '^' + re.escape(line.strip()[:80]).replace('\\ ', ' ')
    return ''


def commit():
    if os.environ.get('GITHUB_SHA'):
        return os.environ['GITHUB_SHA'][:8]
    try:
        return subprocess.run(['git', '-C', str(REPOSITORY), 'rev-parse', '--short=8', 'HEAD'],
                              capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return ''


def update_history(path, entries, fired, ran):
    """Counts, for each entry, the runs of its suite on one of its cells since it last fired."""
    path = Path(path)
    history = {'format': HISTORY_FORMAT, 'runs': 0, 'entries': {}}
    if path.is_file():
        try:
            loaded = json.loads(path.read_text())
            if loaded.get('format') == HISTORY_FORMAT:
                history = loaded
        except ValueError:
            pass
    history['runs'] += 1
    today = datetime.date.today().isoformat()
    known = {}
    for entry in entries:
        state = history['entries'].get(entry.key(), {'since': 0, 'fired': 0, 'runs': 0, 'tracked': today})
        relevant = any(suite == entry.suite and any(fnmatch.fnmatchcase(cell, one) for one in
                                                    entry.fields.get('cells', '').split()) for suite, cell in ran)
        if entry.key() in fired:
            state.update(since=0, fired=state['fired'] + fired[entry.key()], last=f'{today} {commit()}'.strip())
        elif relevant:
            state['since'] += 1
        state['runs'] += 1 if relevant or entry.key() in fired else 0
        known[entry.key()] = state
    history['entries'] = known  # entries no longer registered are forgotten
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(history, indent=1, sort_keys=True) + '\n')
    return history


def report(args):
    entries = load(args.registry)
    by_place = {entry.where(): entry for entry in entries}
    cases, ran = records(args.root)
    failures = [case for case in cases if case['verdict'] == 'fail']
    flakes = [case for case in cases if case['verdict'] == 'flaky']
    registered = [case for case in cases if case['verdict'] == 'flaky-registered']

    def entry_of(case):
        place = case['entry']
        if not place:
            return None
        name, _, line = place.rpartition(':')
        try:
            name = str(Path(name).resolve().relative_to(REPOSITORY))
        except ValueError:
            pass
        return by_place.get(f'{name}:{line}')

    fired = {}
    for case in registered:
        entry = entry_of(case)
        if entry:
            fired[entry.key()] = fired.get(entry.key(), 0) + 1
    history = update_history(args.history, entries, fired, ran) if args.history else None
    removable = []
    if history:
        removable = [entry for entry in entries
                     if history['entries'].get(entry.key(), {}).get('since', 0) >= args.quiet_runs]

    evidence = Path(args.evidence) if args.evidence else None
    if evidence and cases:
        evidence.mkdir(parents=True, exist_ok=True)
        for case in cases:
            for log in case['logs'].split():
                source = Path(log)
                if source.is_file():
                    destination = evidence / case['suite'] / source.name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(source, destination)

    text, markdown = [], []
    count = (f'{len(failures)} failures, {len(flakes)} unregistered flakes, {len(registered)} registered '
             f'flakes that fired (of {len(entries)} entries in {Path(args.registry).name})')
    text.append(f'flaky: {count}')
    markdown += ['### Failures and flakes (tests/flaky, runtime/refactor/49-flaky.md)', '', count + '.', '']

    def section(title, explanation, items, extra=None):
        if not items:
            return
        text.append(f'flaky: {title}:')
        markdown.extend([f'#### {title}', '', explanation, ''])
        for case in items:
            entry = entry_of(case)
            text.append(f'  {case["suite"]}:{case["case"]} on {case["cell"]}: attempts {case["attempts"]}')
            text.append(f'    reproduce: {case["reproduce"]}')
            if entry:
                text.append(f'    registered: {entry.where()} ({entry.fields.get("todo", "")})')
            markdown.append(f'- **`{case["suite"]}:{case["case"]}`** on `{case["cell"]}`, attempts '
                            f'`{case["attempts"]}`' + (f', registered at `{entry.where()}`' if entry else ''))
            markdown.append(f'  - reproduce: `{case["reproduce"]}`')
            logs = case['logs'].split()
            if logs:
                markdown.append(f'  - failed output: {", ".join(f"`{Path(log).name}`" for log in logs)}'
                                + (' (artifact)' if evidence else ''))
            if extra:
                extra(case, logs)
        markdown.append('')

    def failed_output(case, logs):
        if logs:
            text.extend('    | ' + line for line in tail(logs[0]))
            markdown.extend(['', '    ```', *('    ' + line for line in tail(logs[0])), '    ```'])

    def proposal(case, logs):
        failed_output(case, logs)
        stanza = [f'flaky  {case["suite"]}:{case["case"]}  -- WHAT FAILS',
                  f'    cells      {case["cell"]}',
                  f'    first      {datetime.date.today().isoformat()} {commit()}'.rstrip(),
                  f'    signature  {guess_signature(logs[0]) if logs else ""}',
                  f'    reproduce  {case["reproduce"]}',
                  '    todo       runtime/refactor/TODO.md TEXT OF ITS ENTRY']
        text.append('    an entry for tests/flaky/known.txt, once its cause is being looked into:')
        text.extend('      ' + line for line in stanza)
        markdown.extend(['', '  An entry for `tests/flaky/known.txt`, once a TODO.md entry looks into its cause:', '',
                         '    ```', *('    ' + line for line in stanza), '    ```'])

    section('Failures', 'Failed every attempt: a failure as any other.', failures, failed_output)
    section('Unregistered flakes', 'Failed, then passed when run again alone. **The check fails**: either the '
            'change under test made the case flaky, or it already was and is not registered. Not a '
            'deterministic regression: look at the failed output before reverting.', flakes, proposal)
    section('Registered flakes that fired', 'Failed with their registered signature, then passed alone; '
            'they do not fail the check.', registered)
    if history is not None:
        quiet = ', '.join(f'{entry.where()} ({history["entries"][entry.key()]["since"]} runs)' for entry in removable)
        line = (f'history: {history["runs"]} runs recorded; ' +
                (f'quiet for {args.quiet_runs} runs of their suite, can be removed: {quiet}' if removable
                 else f'no entry has been quiet for {args.quiet_runs} runs of its suite'))
        text.append(f'flaky: {line}')
        markdown += [f'History: {line}.', '']
    print('\n'.join(text))
    if args.summary:
        with open(args.summary, 'a') as summary:
            summary.write('\n'.join(markdown) + '\n')
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    command = commands.add_parser('lint')
    command.add_argument('registry', nargs='?', default=str(REGISTRY))
    command = commands.add_parser('lookup')
    command.add_argument('suite')
    command.add_argument('case')
    command.add_argument('cell')
    command.add_argument('logs', nargs='*')
    command.add_argument('--registry', default=str(REGISTRY))
    command = commands.add_parser('report')
    command.add_argument('root', nargs='+')
    command.add_argument('--registry', default=os.environ.get('FLAKY_REGISTRY', str(REGISTRY)))
    command.add_argument('--summary')
    command.add_argument('--evidence')
    command.add_argument('--history')
    command.add_argument('--quiet-runs', type=int, default=30)
    args = parser.parse_args(argv)
    if args.command == 'lint':
        problems = lint(args.registry)
        for problem in problems:
            print(f'flaky: {problem}', file=sys.stderr)
        print(f'flaky: {Path(args.registry).name}: {len(load(args.registry)) if not problems else "?"} entries, '
              f'{len(problems)} problems')
        return 1 if problems else 0
    if args.command == 'lookup':
        entry = lookup(load(args.registry), args.suite, args.case, args.cell,
                       [Path(log).read_text(errors='replace') for log in args.logs])
        if entry:
            print(entry.line)
        return 0 if entry else 1
    return report(args)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
