#!/bin/sh
# Self-test of the reruns and the registry of known intermittent failures
# (runtime/refactor/50-flaky.md), run by check E:
#
#   sh tests/flaky/selftest.sh [OUT_DIR]
#
# The registry (tests/flaky/known.txt) lints; the fixture harness (fixture.sh), with a registry of
# its own, proves each verdict of tests/flaky/flaky.sh: a case that fails every attempt fails, even
# registered; one that fails and then passes alone fails as an unregistered flake, labelled so;
# passes when an entry names it, its cell and a signature that every failed attempt matches; fails
# when the entry is another cell's or its signature misses an attempt. flaky.py lookup (the
# external suites' side) decides each case as flaky.sh did, and flaky.py report lists the three
# kinds, keeps the failed attempts' logs, and reports an entry that stays quiet as one to remove.
# tests/elf-runtime/suite.py's reruns (rerun_failures) decide stand-in cases alike. state.py says of
# a hung program (hang.c) whether it is stuck and where.
# Without python3 the Python half says that it skipped.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$#" -gt 0 ]; then
    out=$1
    rm -rf "$out"
    mkdir -p "$out"
    # The fixture's records are not a run's: flaky.py report, over a check's directory, must not
    # find them under their usual name.
    trap 'mv -f "$out/run/flaky-records.tsv" "$out/run/fixture-records.tsv" 2>/dev/null || :' EXIT
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
problems=0
problem() { printf 'flaky self-test: %s\n' "$*"; problems=$((problems + 1)); }

cat >"$out/known.txt" <<'EOF'
flaky  fixture:registered-*  -- the fixture's registered cases
    cells      *
    first      2026-12-14
    signature  ^FAIL registered: .* \(attempt 1\)$
    reproduce  sh tests/flaky/selftest.sh
    todo       runtime/refactor/50-flaky.md 自检

flaky  fixture:elsewhere  -- registered on another cell only
    cells      no-such-cell
    first      2026-12-14
    signature  ^FAIL registered:
    reproduce  sh tests/flaky/selftest.sh
    todo       runtime/refactor/50-flaky.md 自检

flaky  fixture:never-fails  -- a case that does not fail any more: its entry goes quiet
    cells      *
    first      2026-12-14
    signature  ^FAIL
    reproduce  sh tests/flaky/selftest.sh
    todo       runtime/refactor/50-flaky.md 自检
EOF

status=0
FLAKY_REGISTRY=$out/known.txt sh "$here/fixture.sh" "$out/run" >"$out/run.log" 2>&1 || status=$?
[ "$status" -eq 1 ] || problem "the fixture harness exited $status, not 1"

# Each case's verdict line (fixture.sh's output) and record (flaky-records.tsv).
verdict() { # case pattern record-verdict attempts
    grep -q "^$1: $2" "$out/run.log" || problem "$1: no line \"$1: $2\""
    if [ -n "$3" ]; then
        awk -F '\t' -v c="$1" -v v="$3" -v a="$4" '$1 == "case" && $3 == c && $5 == v && $6 == a { found = 1 }
            END { exit !found }' "$out/run/flaky-records.tsv" ||
            problem "$1: no record of verdict $3, attempts $4"
    elif grep -q "	$1	" "$out/run/flaky-records.tsv"; then
        problem "$1: recorded although it passed"
    fi
}
verdict passes 'ok$' '' ''
verdict fails-once 'FAILED (flaky: failed, then passed on attempt 2 alone; not registered' flaky fail,pass
verdict registered-once 'ok (flaky, registered at .*known.txt:1: failed, then passed on attempt 2' flaky-registered fail,pass
verdict registered-other-output 'FAILED (flaky: failed, then passed on attempt 2 alone; not registered' flaky fail,pass
verdict elsewhere 'FAILED (flaky: ' flaky fail,pass
verdict fails-twice 'FAILED (flaky: failed, then passed on attempt 3 alone' flaky fail,fail,pass
verdict registered-twice 'FAILED (flaky: failed, then passed on attempt 3 alone' flaky fail,fail,pass
verdict registered-always 'FAILED (failed all 3 attempts: a failure, though .*known.txt:1 registers it as flaky)' fail fail,fail,fail
grep -q '^fixture cases failed: fails-once registered-other-output elsewhere fails-twice registered-twice registered-always$' \
    "$out/run.log" || problem "the harness's summary line names other cases"
# The failed attempts' output is kept, one log per attempt; the passing attempt's is the case's.
for log in fails-once.attempt1 fails-twice.attempt1 fails-twice.attempt2 registered-always.attempt3; do
    grep -q '^FAIL ' "$out/run/$log.log" || problem "$log.log does not hold the failed output"
done
[ ! -e "$out/run/fails-once.attempt2.log" ] || problem "the passing attempt was kept as a failed one"
grep -q '^ran	fixture	' "$out/run/flaky-records.tsv" || problem 'no record that the suite ran'

if ! command -v python3 >/dev/null 2>&1; then
    printf 'flaky self-test: flaky.py: skipped (no python3)\n'
else
    python3 "$here/flaky.py" lint || problem 'tests/flaky/known.txt does not lint'
    python3 "$here/flaky.py" lint "$out/known.txt" >/dev/null || problem "the fixture's registry does not lint"
    # flaky.py lookup decides as flaky.sh did, for every case with failed attempts.
    awk -F '\t' '$1 == "case" && $5 != "fail" { print $3 "\t" $4 "\t" $5 "\t" $8 }' "$out/run/flaky-records.tsv" |
        while IFS='	' read -r name cell kind logs; do
            # shellcheck disable=SC2086 # one log per word
            if python3 "$here/flaky.py" lookup --registry "$out/known.txt" fixture "$name" "$cell" $logs >/dev/null; then
                [ "$kind" = flaky-registered ] || echo "$name"
            else
                [ "$kind" = flaky ] || echo "$name"
            fi
        done >"$out/disagree"
    [ ! -s "$out/disagree" ] || problem "flaky.py lookup decides otherwise for: $(tr '\n' ' ' <"$out/disagree")"
    # The report: three runs of history, in which never-fails stays quiet.
    for run in 1 2 3; do
        python3 "$here/flaky.py" report "$out/run" --registry "$out/known.txt" --summary "$out/summary.md" \
            --evidence "$out/evidence" --history "$out/history.json" --quiet-runs 2 >"$out/report.$run" ||
            problem "flaky.py report failed"
    done
    grep -q '^flaky: 1 failures, 5 unregistered flakes, 1 registered flakes that fired (of 3 entries' "$out/report.3" ||
        problem 'the report counts otherwise'
    grep -q '^    reproduce: FLAKY_REGISTRY=REGISTRY sh tests/flaky/fixture.sh OUT  # case fails-once$' "$out/report.3" ||
        problem 'the report gives no reproduction command'
    grep -q '^      flaky  fixture:fails-once  -- WHAT FAILS$' "$out/report.3" ||
        problem 'the report proposes no entry for an unregistered flake'
    if ! grep -q 'can be removed: .*known.txt:15 (3 runs)' "$out/report.3" || grep -q 'can be removed' "$out/report.1"; then
        problem 'the quiet entry is not reported as one that can be removed (after 2 runs), or too early'
    fi
    grep -q 'can be removed: .*known.txt:1 ' "$out/report.3" && problem 'an entry that fired is reported as removable'
    for heading in '#### Failures' '#### Unregistered flakes' '#### Registered flakes that fired'; do
        grep -q "^$heading" "$out/summary.md" || problem "the summary has no \"$heading\""
    done
    [ -f "$out/evidence/fixture/fails-twice.attempt2.log" ] || problem 'the evidence does not keep the failed attempts'
    # tests/elf-runtime/suite.py's own cases (the Go workloads of check U): rerun_failures over
    # stand-in cases that fail their first N attempts, with a registry of its own.
    python3 - "$here/../elf-runtime" "$out/suite" >"$out/suite.log" 2>&1 <<'EOF' || problem "suite.py's reruns decided otherwise: $(grep '^problem' "$out/suite.log" | tr '\n' ' ')"
import sys
import types
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import suite
out = Path(sys.argv[2])
out.mkdir(parents=True)
(out / 'known.txt').write_text('flaky  elf-runtime:registered-*  -- stand-ins\n    cells      linux-native-*\n'
                               '    first      2026-12-14\n    signature  ^FAIL attempt [0-9]$\n'
                               '    reproduce  sh tests/flaky/selftest.sh\n    todo       runtime/refactor/50-flaky.md 自检\n')
load = suite.flaky.load
suite.flaky.load = lambda: load(out / 'known.txt')
failing = {'passes': 0, 'fails-once': 1, 'registered-once': 1, 'registered-always': 9}
args = types.SimpleNamespace(no_rerun=False, json=out / 'linux-native.json')
(out / 'linux-native.flaky').mkdir()
results, tries = [], {}
for case in suite.rerun_failures(args, list(failing), results, 'linux-native-x86_64'):
    tries[case] = tries.get(case, 0) + 1
    record = {'case': case, 'trial': 1, 'result': 'PASS'}
    if tries[case] <= failing[case]:
        record.update(result='FAIL', detail=f'FAIL attempt {tries[case]}')
    results.append(record)
got = {record['case']: (record['result'], record.get('detail', '')) for record in results}
want = {'passes': ('PASS', ''), 'fails-once': ('FAIL', 'flaky (passed on rerun): failed, then passed on attempt 2'),
        'registered-once': ('PASS', ''), 'registered-always': ('FAIL', 'failed all 3 attempts: FAIL attempt 3')}
problems = [case for case in want if len(results) != 4 or got[case][0] != want[case][0]
            or not got[case][1].startswith(want[case][1])]
problems += [] if 'flaky' in results[2] and len(results[1]['attempts']) == 2 else ['registered-once']
records = (out / 'linux-native.flaky' / 'flaky-records.tsv').read_text().splitlines()
verdicts = [line.split('\t')[4] + ' ' + line.split('\t')[5] for line in records]
problems += [] if verdicts == ['flaky fail,pass', 'flaky-registered fail,pass', 'fail fail,fail,fail'] else ['records']
problems += [] if (out / 'linux-native.flaky' / 'registered-always.attempt3.log').is_file() else ['logs']
for case in problems:
    print(f'problem {case}: {got.get(case)}')
(out / 'linux-native.flaky' / 'flaky-records.tsv').rename(out / 'linux-native.flaky' / 'fixture-records.tsv')
sys.exit(bool(problems))
EOF
    # What a hung test was doing (state.py), as the external suites' runner asks at a timeout.
    if [ "$(uname -s)" != Linux ]; then
        state_check='state.py: skipped (it reads Linux'"'"'s /proc)'
    elif ! ${CC:-cc} -O1 -pthread "$here/hang.c" -o "$out/hang" 2>"$out/hang.log"; then
        problem "hang.c does not compile: $(tail -n 3 "$out/hang.log")"
    else
        state_check='state.py: ok (stuck and spinning told apart, and where each thread stands)'
        python3 - "$here/../elf-runtime" "$out/hang" >"$out/state.log" 2>&1 <<'EOF' || problem "state.py: $(tail -n 60 "$out/state.log")"
import re
import sys
sys.path.insert(0, sys.argv[1])
import backends
for word, says in (('stuck', 'none ran: it is stuck'), ('spins', 'some ran: it is slow, or it spins')):
    launch = backends.Launch([sys.argv[2], word], {}, None)
    fields = backends.execute(launch, '/', 0.5)
    state = fields['state']
    print(state)
    assert fields['timed_out'] and says in state, word
    assert re.search(r'futex wait on 0x[0-9a-f]+ for a change from 0x7: it is 0x7, no timeout\n    at .*waits_here\+', state)
    assert word != 'spins' or re.search(r'in no system call\n    at spins_here\+', state)
assert not backends.execute(backends.Launch(['/bin/true'], {}, None), '/', 30)['state']
EOF
    fi
fi

# The verdicts, one line each; everything when something is wrong.
printf 'flaky self-test: the fixture cases decided as they must:\n'
grep -E '^[a-z-]+: (ok|FAILED)' "$out/run.log" | sed 's/;.*/)/; s/^/  /'
grep -E '^(PASS|FAIL) ' "$out/suite.log" 2>/dev/null | sed 's/;.*//; s/^/  suite.py: /' || :
[ -z "${state_check:-}" ] || printf '  %s\n' "$state_check"
if [ "$problems" -ne 0 ]; then
    sed 's/^/    /' "$out/run.log" "$out/report.3" 2>/dev/null || :
    printf 'flaky self-test: %d problems\n' "$problems"
    exit 1
fi
printf 'flaky self-test: ok (both verdicts: a failure that fails every attempt, a flake that passes on rerun)\n'
