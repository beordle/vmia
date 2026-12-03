#!/bin/sh
# Builds every tests/windows/test_*.c for x86-64 Windows against core/ and the Windows host layer,
# and runs each under Wine (or on Windows, from a POSIX shell).
#
#   sh tests/windows/run.sh [--build-only] [OUT_DIR]
#
# Each test is its own executable: exit status 0 means it passed. ZIG selects zig (default: zig on
# PATH), WINE the command, words split at spaces, that runs a Windows program (default: wine). Wine
# needs an initialised prefix, and a clean environment where the shell's own confuses it:
#   WINE="env -i HOME=$HOME PATH=/usr/bin:/bin WINEPREFIX=$HOME/.wine WINEDEBUG=-all wine"
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
wine=${WINE:-wine}
run=1
if [ "${1:-}" = --build-only ]; then
    run=0
    shift
fi
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

. "$runtime/tools/sources.sh"

# core/ with the Win32 host and the x86-64 ABI, and the Windows host layer the tests are about.
sections="core host-win32 abi-x86_64"
sources="$(runtime_sources "$runtime" $sections)
    $runtime/windows/nt.c $runtime/windows/host_file.c $runtime/windows/file_locks.c $runtime/windows/dir_fs.c $runtime/windows/host_pipe.c
    $runtime/windows/threads.c $runtime/windows/signals.c $runtime/windows/children.c $runtime/windows/wake.c $runtime/windows/broker.c
    $runtime/windows/worker_options.c"

passed=0
failed=
for test in "$here"/test_*.c; do
    name=$(basename "$test" .c)
    # shellcheck disable=SC2046,SC2086 # word lists; paths contain no spaces
    if ! "$zig" cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -Werror \
            -I "$runtime" -I "$runtime/core" $(runtime_cflags "$runtime" $sections) \
            "$test" $sources -lbcrypt -lws2_32 -o "$out/$name.exe" >"$out/$name.build.log" 2>&1; then
        sed 's/^/    /' "$out/$name.build.log"
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
        continue
    fi
    if [ "$run" = 0 ]; then
        printf '%s: built\n' "$name"
        continue
    fi
    # shellcheck disable=SC2086 # WINE is a command with its arguments
    if $wine "$out/$name.exe" >"$out/$name.log" 2>&1; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    else
        sed 's/^/    /' "$out/$name.log"
        printf '%s: FAILED\n' "$name"
        failed="$failed $name"
    fi
done

if [ -n "$failed" ]; then
    printf 'Windows host tests failed:%s\n' "$failed"
    exit 1
fi
[ "$run" = 0 ] || printf 'Windows host tests: %d passed\n' "$passed"
