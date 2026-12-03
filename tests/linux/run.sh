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

# Translated images go to a cache of this run's own, which starts empty.
rm -rf "$out/cache"
ELFRUN_CACHE_DIR=$out/cache
export ELFRUN_CACHE_DIR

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
# Checks that the last run of test NAME wrote a line matching PATTERN to stdout or stderr.
expect_line() { # name stdout|stderr pattern
    if grep -qx -- "$3" "$out/$1.$(test "$2" = stdout && echo out || echo err)"; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (no %s line "%s")\n' "$1" "$2" "$3"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 30
        failed="$failed $1-$2"
    fi
}

# The program's expectations are Linux's: check them on the host kernel first.
for program in smoke smoke_pie; do
    expect "$program-host" 0 env SMOKE_ENV=yes "$out/$program"
done

# Every engine runs the same programs (runtime/linux/engine.h).
for engine in native shadow aot; do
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

# The AOT engine translates the program before it starts, and the next run loads that translation
# from the cache (the guest layout is the same on every run).
for program in smoke smoke_pie; do
    rm -rf "$ELFRUN_CACHE_DIR"
    for round in translate load; do
        test_name=aot-cache-$program-$round
        expect "$test_name" 0 env ELFRUN_ENGINE=aot ELFRUN_SHADOW_TRACE=1 SMOKE_ENV=yes "$worker" "$out/$program"
        if [ "$round" = translate ]; then state='translated ahead of time'; else state='loaded from the cache'; fi
        expect_line "$test_name" stderr "elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: [0-9]* blocks $state"
        expect_line "$test_name" stdout PASSED
    done
done

# The instruction policy: emulated instructions see what the policy says, forbidden ones raise
# SIGILL. RDRAND is only ever emulated here, so the host CPU need not have it.
emulate='rdtsc=emulate,rdtscp=emulate,rdrand=emulate,cpuid-clear=1:0:ecx:0xffffffff'
for engine in shadow aot; do
    test_name=$engine-policy-emulate
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_INSN_POLICY=$emulate "$worker" "$out/smoke" insn
    expect_line "$test_name" stdout 'cpuid-1-ecx 0'
    expect_line "$test_name" stdout 'tsc advances'
    expect_line "$test_name" stdout 'rdrand ready'
    expect "$engine-policy-forbid" 132 sh -c 'ELFRUN_ENGINE=$1 ELFRUN_INSN_POLICY=rdtsc=forbid "$2" "$3" insn; exit $?' \
        sh "$engine" "$worker" "$out/smoke"
done
# Without ELFRUN_ENGINE a policy selects a translating engine; the native engine refuses one.
expect default-engine-policy 0 env ELFRUN_INSN_POLICY=$emulate "$worker" "$out/smoke" insn
expect_line default-engine-policy stdout 'cpuid-1-ecx 0'
expect native-policy 125 env ELFRUN_ENGINE=native ELFRUN_INSN_POLICY=rdtsc=emulate "$worker" "$out/smoke" insn
expect bad-policy 125 env ELFRUN_INSN_POLICY=rdtsc=sometimes "$worker" "$out/smoke" insn

expect worker-usage 2 "$worker"
expect worker-missing-program 125 "$worker" "$out/does-not-exist"

if [ -n "$failed" ]; then
    printf 'linux engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux engine tests: %d passed\n' "$passed"
