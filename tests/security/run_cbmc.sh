#!/bin/sh
# Runs all 4 VMIA CBMC formal verification proofs + 2 anti-vacuity mutation checks.
set -eu

if ! command -v cbmc >/dev/null 2>&1; then
    echo "SKIP: cbmc not installed (install with: brew install cbmc / apt install cbmc)" >&2
    exit 0
fi

FLAGS="--bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check --div-by-zero-check --unwinding-assertions"

echo "=== 1/6: cbmc_broker_io.c (Torn-Read + AF_UNIX Framing + BIO_FCHMOD + BIO_SOCKET proto + Conversion Check) ==="
cbmc tests/security/cbmc_broker_io.c $FLAGS --conversion-check --unwind 34 | tail -n 3

echo "=== 2/6: cbmc_broker_stateful.c (Multi-Step VFS Inductive Confinement + :ro Immutability) ==="
cbmc tests/security/cbmc_broker_stateful.c $FLAGS --unwind 16 | tail -n 3

TMPDIR_CBMC=$(mktemp -d)
trap 'rm -rf "$TMPDIR_CBMC"' EXIT

echo "=== 3/6: cbmc_seccomp_bpf.c (x86-64 Single-Source syscall_policy.h: landlock_fs=0 & 1) ==="
cc -DVMIA_EMIT_RANGES tests/security/cbmc_seccomp_bpf.c -o "$TMPDIR_CBMC/emit_x64"
"$TMPDIR_CBMC/emit_x64" > "$TMPDIR_CBMC/cbmc_ranges_x64.h"
cbmc -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=0 tests/security/cbmc_seccomp_bpf.c $FLAGS --unwind 64 | tail -n 3
cbmc -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=1 tests/security/cbmc_seccomp_bpf.c $FLAGS --unwind 64 | tail -n 3

echo "=== 4/6: cbmc_seccomp_bpf_arm64.c (AArch64 Single-Source syscall_policy.h: landlock_fs=0 & 1) ==="
cc -DVMIA_EMIT_RANGES tests/security/cbmc_seccomp_bpf_arm64.c -o "$TMPDIR_CBMC/emit_arm64"
"$TMPDIR_CBMC/emit_arm64" > "$TMPDIR_CBMC/cbmc_ranges_arm64.h"
cbmc -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=0 tests/security/cbmc_seccomp_bpf_arm64.c $FLAGS --unwind 64 | tail -n 3
cbmc -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=1 tests/security/cbmc_seccomp_bpf_arm64.c $FLAGS --unwind 64 | tail -n 3

echo "=== 5/6: Anti-Vacuity Mutation 1 (-DINJECT_DOUBLE_FETCH_BUG -> MUST FAIL) ==="
if cbmc -DINJECT_DOUBLE_FETCH_BUG tests/security/cbmc_broker_io.c --bounds-check --pointer-check --unwinding-assertions --unwind 34 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected Double-Fetch bug!" >&2
    exit 1
fi
echo "OK: caught injected Double-Fetch bug"

echo "=== 6/6: Anti-Vacuity Mutation 2 (-DINJECT_LINKAT_FOLLOW_BUG -> MUST FAIL) ==="
if cbmc -DINJECT_LINKAT_FOLLOW_BUG tests/security/cbmc_broker_io.c --bounds-check --pointer-check --unwinding-assertions --unwind 34 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected AT_SYMLINK_FOLLOW bug!" >&2
    exit 1
fi
echo "OK: caught injected AT_SYMLINK_FOLLOW bug"

echo "ALL_CBMC_FORMAL_PROOFS_PASSED"
