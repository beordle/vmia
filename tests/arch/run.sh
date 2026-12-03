#!/bin/sh
# Builds the translator for ARCH (runtime/arch/ARCH/, its C files), with the CPU model the
# translator shows the guest (runtime/abi/cpu_model.c), into each tests/arch/ARCH/test_*.c and
# runs it.
#
#   sh tests/arch/run.sh ARCH [OUT_DIR]
#
# Needs an x86-64 Linux host for x86_64: those tests run translated code, with the GS base set as
# the Linux worker sets it. The aarch64 tests only inspect what the translator emits, on any host.
# Tests include tests/core/check.h. CC selects the compiler (default: cc); CFLAGS adds flags.
set -eu

arch=$1
shift
here=$(CDPATH= cd -- "$(dirname -- "$0")/$arch" && pwd)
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
translator="$(runtime_sources "$runtime" "arch-$arch" | grep -v '\.S$') $runtime/abi/cpu_model.c $runtime/abi/isa_policy.c $runtime/core/sha256.c"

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
    printf '%s translator tests failed:%s\n' "$arch" "$failed"
    exit 1
fi
printf '%s translator tests: %d passed\n' "$arch" "$passed"
