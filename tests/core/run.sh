#!/bin/sh
# Builds runtime/core/ for the Linux host and runs every tests/core/test_*.c against it.
#
#   sh tests/core/run.sh [OUT_DIR [TEST ...]]
#
# Each test is its own executable: exit status 0 means it passed. Tests include
# "check.h" for assertions that keep going after a failure and report values.
# TEST is a source basename without .c, such as test_snapshot_process_table.
# CC selects the compiler, words as make takes it (default: cc; "zig cc" is the pinned clang); CFLAGS adds flags, e.g. CFLAGS=-fsanitize=address,undefined.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${CC:-cc}
if [ "$#" -gt 0 ]; then
    out=$1
    shift
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

tests=
if [ "$#" -eq 0 ]; then
    for test in "$here"/test_*.c; do tests="$tests $test"; done
else
    for name in "$@"; do
        case "$name" in
            *[!A-Za-z0-9_]*) printf 'Invalid core test name: %s\n' "$name" >&2; exit 2 ;;
            test_*) ;;
            *) printf 'Invalid core test name: %s\n' "$name" >&2; exit 2 ;;
        esac
        test="$here/$name.c"
        if [ ! -f "$test" ]; then
            printf 'Unknown core test: %s\n' "$name" >&2
            exit 2
        fi
        tests="$tests $test"
    done
fi

. "$runtime/tools/sources.sh"

# shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
# shellcheck disable=SC2086 # CFLAGS is a list of words
set -- -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG ${CFLAGS:-} \
    -I "$runtime" -I "$runtime/core" -I "$here" $(runtime_cflags "$runtime" host-linux fetch)

# The library and the tests compile many at once, through the shared cache of objects
# (tools/objects.sh); the tests then run one by one.
. "$runtime/tools/objects.sh"
objects_init "$runtime"
# Every file of core/ and abi/, on purpose not a target's: all of them must build.
# And the archive and fetch sections (core/util/archive.h, core/fetch/fetch.h), whose zstd and
# Mbed TLS lie outside core/, with Linux's part of fetching and the GLES test backend.
sources="$({ find "$runtime/core" "$runtime/personality" "$runtime/abi" -type f -name '*.c'; runtime_sources "$runtime" host-linux archive fetch fetch-linux host-gles-core | tr ' ' '\n'; } | grep . | LC_ALL=C sort -u | tr '\n' ' ')"
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
if ! objects=$(objects_compile "$out/obj" $cc "$@" -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$out/obj" $sources
    printf 'core unit tests: the library does not build\n'
    exit 1
fi
rm -f "$out/libcore.a"
# shellcheck disable=SC2086
ar rcs "$out/libcore.a" $objects

# shellcheck disable=SC2086
objects_compile "$out/tests" $cc "$@" -- $tests >/dev/null || :
# The links, BUILD_JOBS at once as the compilations are (runtime/tools/objects.sh): a linker can be
# a process of many threads (zig's, one per CPU), and a hundred at once is more tasks than a CI
# runner's cgroup allows ("Cannot fork").
jobs=${BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
links= running=0
for test in $tests; do
    name=$(basename "$test" .c)
    object=$(objects_name "$out/tests" "$test")
    rm -f "$out/$name" "$out/$name.build.failed"
    if [ -f "$object" ]; then
        if [ "$running" -ge "$jobs" ]; then
            wait "${links%% *}" || :
            links=${links#* }
            running=$((running - 1))
        fi
        # shellcheck disable=SC2086 # CFLAGS reaches the link too: a sanitizer needs its runtime
        { $cc ${CFLAGS:-} "$object" "$out/libcore.a" -lpthread -o "$out/$name" || : >"$out/$name.build.failed"; } >"$out/$name.build.log" 2>&1 &
        links="$links$! "
        running=$((running + 1))
    else
        cp "${object%.o}.log" "$out/$name.build.log"
        : >"$out/$name.build.failed"
    fi
done
for link in $links; do wait "$link" || :; done

# A test that fails runs again alone, and one that then passes is a flake: it fails the run unless
# tests/flaky/known.txt registers it (tests/flaky/flaky.sh, refactor/50-flaky.md). The cell names
# the sanitizer, whose timing differs.
case " ${CFLAGS:-} " in
    *sanitize=address*) flaky_variant=-asan ;;
    *sanitize=thread*) flaky_variant=-tsan ;;
    *) flaky_variant= ;;
esac
FLAKY_CELL=${FLAKY_CELL:-$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)$flaky_variant}
. "$here/../flaky/flaky.sh"
flaky_init "$(CDPATH= cd -- "$here/../.." && pwd)" core "$out" \
    "${CFLAGS:+CFLAGS='$CFLAGS' }sh tests/core/run.sh OUT {case}"
core_attempt() { "$out/$1" >"$out/$1.log" 2>&1; }

passed=0
failed=
for test in $tests; do
    name=$(basename "$test" .c)
    if [ -f "$out/$name.build.failed" ]; then
        sed 's/^/    /' "$out/$name.build.log"
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
        continue
    fi
    if "$out/$name" >"$out/$name.log" 2>&1; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    else
        sed 's/^/    /' "$out/$name.log"
        printf '%s: attempt 1 failed; it runs again alone\n' "$name"
        if flaky_retry "$name" "$out/$name.log" core_attempt "$name"; then
            passed=$((passed + 1))
        else
            failed="$failed $name"
        fi
    fi
done
flaky_done

if [ -n "$failed" ]; then
    printf 'core unit tests failed:%s\n' "$failed"
    exit 1
fi
printf 'core unit tests: %d passed\n' "$passed"
