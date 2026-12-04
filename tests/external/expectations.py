"""Expectation files: one per suite and cell, tests/external/<suite>/expectations/<cell>.txt.

    include  x86_64-linux-worker-shadow.txt
    # status  case pattern     bug   -- reason
    fail      fcntl14          #41   -- F_SETLK with a negative l_len is accepted, not EINVAL
    skip      futex_cmp_requeue0[12] -- hangs the worker
    flaky     clock_nanosleep02  https://example/63  -- 10 ms tolerance missed when the host is loaded
    pass      mmap04                 -- passes here although the included file lists it

Every valid case is expected to pass unless an entry says otherwise; the last entry that matches a
case id (fnmatch) wins, include inserting a sibling file's entries in place (README.md, section 5).
"""

from dataclasses import dataclass
import datetime
import fnmatch
import re
from pathlib import Path

STATUSES = ('pass', 'fail', 'skip', 'flaky')


@dataclass(frozen=True)
class Entry:
    status: str
    pattern: str
    bug: str
    reason: str
    path: Path
    line: int

    def matches(self, case_id):
        return fnmatch.fnmatchcase(case_id, self.pattern)

    def where(self):
        return f'{self.path.name}:{self.line}'


class ExpectationError(ValueError):
    pass


def parse_line(text):
    """(status, pattern, bug, reason) of an entry line, None for a blank or comment line, or
    ('include', file, '', '')."""
    stripped = text.strip()
    if not stripped or stripped.startswith('#'):
        return None
    head, separator, reason = stripped.partition(' -- ')
    if not separator and stripped.endswith(' --'):
        head, reason = stripped[:-3], ''
    fields = head.split()
    if fields[0] == 'include' and len(fields) == 2:
        return ('include', fields[1], '', '')
    if fields[0] not in STATUSES or not 2 <= len(fields) <= 3:
        raise ExpectationError(f'expected "<status> <case pattern> [bug] -- reason", got {stripped!r}')
    bug = fields[2] if len(fields) == 3 else ''
    if bug and not (bug.startswith('#') or bug.startswith('https://')):
        raise ExpectationError(f'a bug is #N or an https:// link, got {bug!r}')
    if fields[0] != 'pass' and not reason.strip():
        raise ExpectationError(f'{fields[0]} needs a reason after " -- "')
    return (fields[0], fields[1], bug, reason.strip())


class Expectations:
    def __init__(self, path):
        self.path = Path(path)
        self.entries = self._load(self.path, ())

    def _load(self, path, seen):
        if path in seen:
            raise ExpectationError(f'{path.name}: include loop')
        if not path.is_file():
            raise ExpectationError(f'{path}: no expectation file')
        entries = []
        for number, text in enumerate(path.read_text().splitlines(), 1):
            try:
                parsed = parse_line(text)
            except ExpectationError as error:
                raise ExpectationError(f'{path.name}:{number}: {error}') from None
            if parsed is None:
                continue
            if parsed[0] == 'include':
                entries += self._load(path.parent / parsed[1], seen + (path,))
            else:
                entries.append(Entry(*parsed, path, number))
        return entries

    def lookup(self, case_id):
        """The entry that decides case_id, or None (expected to pass)."""
        found = None
        for entry in self.entries:
            if entry.matches(case_id):
                found = entry
        return found

    def unmatched(self, case_ids):
        """Entries that match none of case_ids: stale after a rename upstream."""
        return [entry for entry in self.entries if not any(entry.matches(case) for case in case_ids)]


def default_reason(signature, today=None):
    day = (today or datetime.date.today()).isoformat()
    return f'baseline {day}: {signature or "no message"}'


GENERATED = re.compile(r'baseline \d{4}-\d{2}-\d{2}: (.*)')


def refreshed(text, parsed, signatures, today=None):
    """An entry line whose reason update generated, with the reason its cases fail for now: the
    first of signatures, the failing cases' own. A reason someone wrote stays as it is, and so does
    a generated one that still says why."""
    generated = GENERATED.fullmatch(parsed[3])
    if not generated or not signatures or generated.group(1) in signatures:
        return text
    bug = f'  {parsed[2]}' if parsed[2] else ''
    return f'{parsed[0]}  {parsed[1]}{bug}  -- {default_reason(signatures[0], today)}'


def collapse(failing, passing_or_unknown):
    """Patterns for the failing case ids: a whole binary 'name:*' when every case of it fails (ids
    of the form binary:case), each id otherwise."""
    groups = {}
    for case in failing:
        prefix, colon, _ = case.partition(':')
        groups.setdefault(prefix if colon else None, []).append(case)
    patterns = []
    other = {case.partition(':')[0] for case in passing_or_unknown if ':' in case}
    for prefix, cases in groups.items():
        if prefix is not None and prefix not in other and len(cases) > 1:
            patterns.append((f'{prefix}:*', sorted(cases)))
        else:
            patterns += [(case, [case]) for case in sorted(cases)]
    return patterns


def update(path, verdicts, signatures, run_cases, today=None, every_case=None):
    """Rewrites the cell's own file from a run: entries whose cases all pass now go, entries that
    still apply stay with their bugs, comments and the reasons someone wrote (a generated reason
    is refreshed when its cases fail for another one now), and each regression gets a fail line
    with a generated reason. verdicts maps every case id the run decided to its verdict; signatures
    maps failing ids to their signatures; run_cases are the ids the run covered. every_case, given
    for a run of the whole suite, is every case id there is: entries that match none of them are
    stale and go too. Returns (removed, added) counts."""
    path = Path(path)
    lines = path.read_text().splitlines() if path.exists() else [
        f'# Expectations for {path.stem} (tests/external/README.md, section 5). Generated by',
        '# suite.py --update-expectations; replace generated reasons with real ones.',
    ]
    kept, removed, decided = [], 0, set()
    for text in lines:
        parsed = parse_line(text)
        if parsed and parsed[0] != 'include' and every_case is not None and not any(
                fnmatch.fnmatchcase(case, parsed[1]) for case in every_case):
            removed += 1
            continue
        if parsed and parsed[0] == 'fail':
            matching = [case for case in run_cases if fnmatch.fnmatchcase(case, parsed[1])]
            passing = [case for case in matching if verdicts.get(case) == 'unexpected-pass']
            decided.update(passing)
            if passing:
                removed += 1
                # A pattern some of whose cases pass now becomes a line per case that still fails.
                bug = f'  {parsed[2]}' if parsed[2] else ''
                kept += [f'fail  {case}{bug}  -- {parsed[3]}' for case in matching
                         if verdicts.get(case) == 'expected-fail']
                continue
            text = refreshed(text, parsed, [signatures[case] for case in matching
                                            if verdicts.get(case) == 'expected-fail' and case in signatures], today)
        kept.append(text)
    regressions = sorted(case for case, verdict in verdicts.items() if verdict == 'regression')
    passing = [case for case in run_cases if verdicts.get(case) not in ('regression',)]
    added = 0
    for pattern, cases in collapse(regressions, passing):
        kept.append(f'fail  {pattern}  -- {default_reason(signatures.get(cases[0], ""), today)}')
        added += 1
    # A case an included file lists as failing that passes here: this file says so.
    for case in sorted(case for case, verdict in verdicts.items() if verdict == 'unexpected-pass' and case not in decided):
        kept.append(f'pass  {case}  -- passes here although an included file lists it')
        added += 1
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(kept) + '\n')
    return removed, added
