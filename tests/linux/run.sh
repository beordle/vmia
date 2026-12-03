#!/bin/sh
# Builds the Linux x86-64 worker (runtime/linux/) and runs guest programs with each of its engines.
#
#   sh tests/linux/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host with FSGSBASE and Linux 5.11 or later, and zig to build the static
# musl guest programs (ZIG, default: zig on PATH). CC selects the compiler for the worker.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

sh "$runtime/linux/build.sh" "$out"
worker=$out/elfrun-linux

# Two link forms of the same program: a fixed-address executable and a static PIE.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/smoke.c" -o "$out/smoke"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/smoke.c" -o "$out/smoke_pie"

failed=
passed=0
expect() { # name expected-status command...
    name=$1 expected=$2
    shift 2
    status=0
    "$@" >"$out/$name.out" 2>"$out/$name.err" </dev/null || status=$?
    if [ "$status" -eq "$expected" ]; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    else
        printf '%s: FAILED (status %s, expected %s)\n' "$name" "$status" "$expected"
        sed 's/^/    /' "$out/$name.out" "$out/$name.err" | tail -n 30
        failed="$failed $name"
    fi
}

# The program's expectations are Linux's: check them on the host kernel first.
for program in smoke smoke_pie; do
    expect "$program-host" 0 env SMOKE_ENV=yes "$out/$program"
done

# Every engine runs the same programs (runtime/linux/engine.h).
for engine in native shadow; do
    run() { env ELFRUN_ENGINE=$engine "$@"; }
    for program in smoke smoke_pie; do
        test_name=$engine-$program
        expect "$test_name" 0 run SMOKE_ENV=yes "$worker" "$out/$program"
        if ! grep -qx PASSED "$out/$test_name.out" || ! grep -qx 'smoke stderr' "$out/$test_name.err"; then
            printf '%s: FAILED (output)\n' "$test_name"
            failed="$failed $test_name-output"
        fi
        expect "$test_name-exit" 42 run "$worker" "$out/$program" exit 42
        # A fault with no guest handler ends the process with SIGSEGV, as on Linux.
        expect "$test_name-fault" 139 sh -c 'ELFRUN_ENGINE=$1 "$2" "$3" fault; exit $?' sh "$engine" "$worker" "$out/$program"
    done
done
expect worker-usage 2 "$worker"
expect worker-missing-program 125 "$worker" "$out/does-not-exist"

if [ -n "$failed" ]; then
    printf 'linux engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux engine tests: %d passed\n' "$passed"
