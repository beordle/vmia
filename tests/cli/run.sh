#!/bin/sh
# Builds the command line's syntax (runtime/cli/command.c) with the instance specification it
# fills in, and runs every tests/cli/test_*.c against them. No host is involved.
#
#   sh tests/cli/run.sh [OUT_DIR]
#
# CC selects the compiler (default: cc); CFLAGS adds flags, as for tests/core/run.sh.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${CC:-cc}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" cli-tests)

failed=0 passed=0
for test in "$here"/test_*.c; do
    name=$(basename "$test" .c)
    # shellcheck disable=SC2086 # CFLAGS is a list of words; one path per word
    if ! "$cc" -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG ${CFLAGS:-} \
            -I "$runtime" -I "$here/../core" "$test" $sources -o "$out/$name"; then
        printf '%s: does not build\n' "$name"
        failed=$((failed + 1))
    elif "$out/$name"; then
        printf '%s: ok\n' "$name"
        passed=$((passed + 1))
    else
        printf '%s: FAILED\n' "$name"
        failed=$((failed + 1))
    fi
done
printf 'command line unit tests: %d passed' "$passed"
[ "$failed" -eq 0 ] || printf ', %d FAILED' "$failed"
printf '\n'
[ "$failed" -eq 0 ]
