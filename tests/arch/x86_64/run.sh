#!/bin/sh
# Builds the x86-64 translator (runtime/arch/x86_64/), with the CPU model its instruction policy
# shows (runtime/abi/cpu_model.c), into each tests/arch/x86_64/test_*.c and
# runs it.
#
#   sh tests/arch/x86_64/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host: the tests run translated code, with the GS base set as the Linux
# worker sets it. Tests include tests/core/check.h. CC selects the compiler (default: cc); CFLAGS
# adds flags.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../../runtime" && pwd)
cc=${CC:-cc}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

. "$runtime/tools/sources.sh"

# shellcheck disable=SC2086 # CFLAGS is a list of words
set -- -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG ${CFLAGS:-} \
    -I "$runtime" -I "$here/../../core"
translator="$(runtime_sources "$runtime" arch-x86_64 | grep -v '\.S$') $runtime/abi/cpu_model.c"

passed=0
failed=
for test in "$here"/test_*.c; do
    name=$(basename "$test" .c)
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    if ! "$cc" "$@" "$test" $translator -o "$out/$name" 2>"$out/$name.build.log"; then
        sed 's/^/    /' "$out/$name.build.log"
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
        continue
    fi
    if "$out/$name" >"$out/$name.log" 2>&1; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
        sed 's/^/    /' "$out/$name.log"
    else
        sed 's/^/    /' "$out/$name.log"
        printf '%s: FAILED\n' "$name"
        failed="$failed $name"
    fi
done

if [ -n "$failed" ]; then
    printf 'x86-64 translator tests failed:%s\n' "$failed"
    exit 1
fi
printf 'x86-64 translator tests: %d passed\n' "$passed"
