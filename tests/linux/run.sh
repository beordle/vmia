#!/bin/sh
# Builds the Linux x86-64 worker (runtime/linux/) and runs guest programs with it.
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
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/native_smoke.c" -o "$out/native_smoke"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/native_smoke.c" -o "$out/native_smoke_pie"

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
for program in native_smoke native_smoke_pie; do
    expect "$program-host" 0 env SMOKE_ENV=yes "$out/$program"
done

for program in native_smoke native_smoke_pie; do
    expect "$program" 0 env SMOKE_ENV=yes "$worker" "$out/$program"
    if ! grep -qx PASSED "$out/$program.out" || ! grep -qx 'smoke stderr' "$out/$program.err"; then
        printf '%s: FAILED (output)\n' "$program"
        failed="$failed $program-output"
    fi
    expect "$program-exit" 42 "$worker" "$out/$program" exit 42
    # A fault with no guest handler ends the process with SIGSEGV, as on Linux.
    expect "$program-fault" 139 sh -c '"$1" "$2" fault; exit $?' sh "$worker" "$out/$program"
done
expect worker-usage 2 "$worker"
expect worker-missing-program 125 "$worker" "$out/does-not-exist"

if [ -n "$failed" ]; then
    printf 'linux native engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux native engine tests: %d passed\n' "$passed"
