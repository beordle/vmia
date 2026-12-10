#!/bin/sh
# Runs all 4 VMIA CBMC formal verification proofs + 2 anti-vacuity mutation checks.
set -eu

if ! command -v cbmc >/dev/null 2>&1; then
    echo "SKIP: cbmc not installed (install with: brew install cbmc / apt install cbmc)" >&2
    exit 0
fi

FLAGS="--bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check --div-by-zero-check --unwinding-assertions"

TMPDIR_CBMC=$(mktemp -d)
trap 'rm -rf "$TMPDIR_CBMC"' EXIT

run_proof() {
    if ! cbmc "$@" >"$TMPDIR_CBMC/out.log" 2>&1; then
        tail -n 30 "$TMPDIR_CBMC/out.log" >&2
        exit 1
    fi
    tail -n 3 "$TMPDIR_CBMC/out.log"
}

echo "=== 1/10: cbmc_broker_io.c (Torn-Read + AF_UNIX Framing + BIO_FCHMOD + BIO_SOCKET proto + Conversion Check) ==="
run_proof tests/security/cbmc_broker_io.c $FLAGS --conversion-check --unwind 34

echo "=== 2/10: cbmc_broker_stateful.c (Multi-Step VFS Inductive Confinement + :ro Immutability) ==="
run_proof tests/security/cbmc_broker_stateful.c $FLAGS --unwind 16

echo "=== 3/10: cbmc_seccomp_bpf.c (x86-64 Single-Source syscall_policy.h: landlock_fs=0 & 1) ==="
cc -DVMIA_EMIT_RANGES tests/security/cbmc_seccomp_bpf.c -o "$TMPDIR_CBMC/emit_x64"
"$TMPDIR_CBMC/emit_x64" > "$TMPDIR_CBMC/cbmc_ranges_x64.h"
run_proof -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=0 tests/security/cbmc_seccomp_bpf.c $FLAGS --unwind 64
run_proof -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=1 tests/security/cbmc_seccomp_bpf.c $FLAGS --unwind 64

echo "=== 4/10: cbmc_seccomp_bpf_arm64.c (AArch64 Single-Source syscall_policy.h: landlock_fs=0 & 1) ==="
cc -DVMIA_EMIT_RANGES tests/security/cbmc_seccomp_bpf_arm64.c -o "$TMPDIR_CBMC/emit_arm64"
"$TMPDIR_CBMC/emit_arm64" > "$TMPDIR_CBMC/cbmc_ranges_arm64.h"
run_proof -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=0 tests/security/cbmc_seccomp_bpf_arm64.c $FLAGS --unwind 64
run_proof -I"$TMPDIR_CBMC" -DVERIFY_LANDLOCK_FS=1 tests/security/cbmc_seccomp_bpf_arm64.c $FLAGS --unwind 64

echo "=== 5/10: cbmc_aarch64_decode.c (Exhaustive 2^32 AArch64 Shadow Decoder + PAC/TLS/x28) ==="
# Note: omits --unsigned-overflow-check because A64 PC-relative negative branch offsets use
# well-defined C11 uint64_t two's-complement modular addition `pc + (uint64_t)neg_off`.
run_proof -Iruntime -Iruntime/host/posix tests/security/cbmc_aarch64_decode.c \
    --bounds-check --pointer-check --signed-overflow-check --div-by-zero-check --unwinding-assertions \
    --unwind 8

echo "=== 6/10: cbmc_x86_decode.c (Exhaustive 15-Byte x86-64 Decoder + 64-Bit FS/GS + Cross-Page Hybrid) ==="
printf '#pragma once\n#define __cpuid_count(l, s, a, b, c, d) ((a)=(b)=(c)=(d)=0)\n' > "$TMPDIR_CBMC/cpuid.h"
run_proof -Iruntime -Iruntime/host/posix -I"$TMPDIR_CBMC" tests/security/cbmc_x86_decode.c $FLAGS --unwind 20

echo "=== 7/10: Anti-Vacuity Mutation 1 (-DINJECT_DOUBLE_FETCH_BUG -> MUST FAIL) ==="
if cbmc -DINJECT_DOUBLE_FETCH_BUG tests/security/cbmc_broker_io.c --bounds-check --pointer-check --unwinding-assertions --unwind 34 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected Double-Fetch bug!" >&2
    exit 1
fi
echo "OK: caught injected Double-Fetch bug"

echo "=== 8/10: Anti-Vacuity Mutation 2 (-DINJECT_LINKAT_FOLLOW_BUG -> MUST FAIL) ==="
if cbmc -DINJECT_LINKAT_FOLLOW_BUG tests/security/cbmc_broker_io.c --bounds-check --pointer-check --unwinding-assertions --unwind 34 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected AT_SYMLINK_FOLLOW bug!" >&2
    exit 1
fi
echo "OK: caught injected AT_SYMLINK_FOLLOW bug"

echo "=== 9/10: Anti-Vacuity Mutation 3 (-DINJECT_X86_GS_DS_BUG -> MUST FAIL) ==="
if cbmc -Iruntime -Iruntime/host/posix -I"$TMPDIR_CBMC" -DINJECT_X86_GS_DS_BUG tests/security/cbmc_x86_decode.c --bounds-check --pointer-check --unwinding-assertions --unwind 20 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected 0x65 0x3E GS+DS prefix bug!" >&2
    exit 1
fi
echo "OK: caught injected 0x65 0x3E GS+DS prefix bug"

echo "=== 10/10: Anti-Vacuity Mutation 4 (-DINJECT_AARCH64_PAC_BUG -> MUST FAIL) ==="
if cbmc -Iruntime -Iruntime/host/posix -DINJECT_AARCH64_PAC_BUG tests/security/cbmc_aarch64_decode.c --bounds-check --pointer-check --unwinding-assertions --unwind 8 >/dev/null 2>&1; then
    echo "FAIL: CBMC did not catch injected AArch64 RETAA PAC copy bug!" >&2
    exit 1
fi
echo "OK: caught injected AArch64 RETAA PAC copy bug"

echo "ALL_CBMC_FORMAL_PROOFS_PASSED"
