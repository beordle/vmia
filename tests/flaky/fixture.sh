#!/bin/sh
# A harness of fixture cases for the self-test (selftest.sh): each case fails on the attempts its
# name says and passes on the others, through tests/flaky/flaky.sh as tests/core/run.sh uses it.
#
#   FLAKY_REGISTRY=REGISTRY sh tests/flaky/fixture.sh OUT_DIR
#
# Exit status 1 when a case failed, as a harness's.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out=$1
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)
. "$here/flaky.sh"
flaky_init "$root" fixture "$out" "FLAKY_REGISTRY=REGISTRY sh tests/flaky/fixture.sh OUT  # case {case}"

# One attempt of a case: the Nth attempt fails when N is in its list, with its message.
attempt() { # name failing-attempts message
    count=$(cat "$out/$1.count" 2>/dev/null || echo 0)
    count=$((count + 1))
    echo "$count" >"$out/$1.count"
    case " $2 " in
        *" $count "*) printf 'attempt %d\nFAIL %s (attempt %d)\n' "$count" "$3" "$count" >"$out/$1.log"; return 1 ;;
    esac
    printf 'attempt %d\nok\n' "$count" >"$out/$1.log"
}

passed=0 failed=
case_() { # name failing-attempts message
    rm -f "$out/$1.count"
    if attempt "$@"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        sed 's/^/    /' "$out/$1.log"
        printf '%s: attempt 1 failed; it runs again alone\n' "$1"
        if flaky_retry "$1" "$out/$1.log" attempt "$@"; then
            passed=$((passed + 1))
        else
            failed="$failed $1"
        fi
    fi
}

case_ passes '' ''
case_ fails-once '1' 'the first attempt fails'
case_ registered-once '1' 'registered: the first attempt fails'
case_ registered-other-output '1' 'a failure the signature does not name'
case_ elsewhere '1' 'registered: but on another cell'
case_ fails-twice '1 2' 'the first two attempts fail'
case_ registered-twice '1 2' 'registered: its signature names the first attempt only'
case_ registered-always '1 2 3' 'registered: every attempt fails'
flaky_done

if [ -n "$failed" ]; then
    printf 'fixture cases failed:%s\n' "$failed"
    exit 1
fi
printf 'fixture cases: %d passed\n' "$passed"
