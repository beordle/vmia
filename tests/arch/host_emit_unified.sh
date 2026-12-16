#!/bin/sh
# Unified end-to-end verification for M1-M4 native host codegen stack (refactor/56-host-emit.md):
#   1. Layout rule check (runtime/tools/check_layout.sh)
#   2. AArch64 stack tests (test_aarch64_asm, test_ir_emit_aarch64, test_wasm_jit_aarch64) on arm64
#   3. x86-64 stack tests (test_host_emit_x86_64) on x86_64 (native or macOS Rosetta)
#   4. 3-way parity check: compile a real C workload (CRC32, prime sieve, quicksort, bitmix, f64 dot)
#      to wasm32-freestanding and assert bit-exact agreement across Native C, AArch64 WASM JIT,
#      and x86-64 WASM JIT (when zig and both execution targets are available).
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

printf '==> [1/4] layout check\n'
sh runtime/tools/check_layout.sh

os=$(uname -s)
arch=$(uname -m)

run_a64=0
run_x64=0
x64_cc_flags=""
x64_runner=""

if [ "$arch" = "arm64" ] || [ "$arch" = "aarch64" ]; then
    run_a64=1
    if [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; then
        run_x64=1
        x64_cc_flags="-arch x86_64"
        x64_runner="arch -x86_64"
    fi
elif [ "$arch" = "x86_64" ]; then
    run_x64=1
fi

if [ "$run_a64" = 1 ]; then
    printf '==> [2/4] AArch64 M1+M2+M3 suite (strict ASan+UBSan)\n'
    a64_srcs=$(runtime_target_sources runtime arch-aarch64-tests | grep -v '\.S$')
    a64_cflags=$(runtime_target_cflags runtime arch-aarch64-tests)
    for t in test_aarch64_asm test_ir_emit_aarch64 test_wasm_jit_aarch64; do
        # shellcheck disable=SC2086
        cc -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG \
            -fsanitize=undefined,address -fno-sanitize-recover=all \
            -I runtime -I tests/core $a64_cflags \
            "tests/arch/aarch64/$t.c" $a64_srcs -lm -o "$out/$t"
        "$out/$t"
        printf '  %s: ok\n' "$t"
    done
else
    printf '==> [2/4] AArch64 live suite skipped (host=%s)\n' "$arch"
fi

if [ "$run_x64" = 1 ]; then
    printf '==> [3/4] x86-64 M4 suite (strict UBSan)\n'
    x64_srcs=$(runtime_target_sources runtime arch-x86_64-tests | grep -v '\.S$')
    x64_cflags=$(runtime_target_cflags runtime arch-x86_64-tests)
    # shellcheck disable=SC2086
    cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG \
        -fsanitize=undefined -fno-sanitize-recover=all \
        -I runtime -I tests/core $x64_cflags \
        tests/arch/x86_64/test_host_emit_x86_64.c $x64_srcs -lm -o "$out/test_host_emit_x86_64"
    # shellcheck disable=SC2086
    $x64_runner "$out/test_host_emit_x86_64"
    printf '  test_host_emit_x86_64: ok\n'
else
    printf '==> [3/4] x86-64 live suite skipped (host=%s)\n' "$arch"
fi

zig=${ZIG:-$(command -v zig 2>/dev/null || true)}
if [ -n "$zig" ] && command -v "$zig" >/dev/null 2>&1; then
    printf '==> [4/4] Cross-arch C -> WASM JIT 3-way bit-exact parity\n'
    cat >"$out/workload.c" <<'EOF'
#include <stdint.h>
#ifdef WASM_GUEST
#define EXPORT(name) __attribute__((export_name(name)))
#else
#define EXPORT(name)
#endif

static uint32_t g_arr[256];

static void qsort_u32(uint32_t *a, int lo, int hi) {
    if (lo >= hi) return;
    uint32_t pivot = a[(lo + hi) >> 1];
    int i = lo, j = hi;
    while (i <= j) {
        while (a[i] < pivot) ++i;
        while (a[j] > pivot) --j;
        if (i <= j) {
            uint32_t t = a[i]; a[i] = a[j]; a[j] = t;
            ++i; --j;
        }
    }
    if (lo < j) qsort_u32(a, lo, j);
    if (i < hi) qsort_u32(a, i, hi);
}

EXPORT("run_all")
uint64_t run_all(uint32_t seed_in) {
    uint64_t s = (uint64_t)seed_in ^ UINT64_C(0x9e3779b97f4a7c15);
    for (int i = 0; i < 256; ++i) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        g_arr[i] = (uint32_t)s;
    }
    qsort_u32(g_arr, 0, 255);
    // Verify sorted + CRC32 over sorted array
    uint32_t crc = 0xffffffffu;
    for (int i = 0; i < 256; ++i) {
        if (i > 0 && g_arr[i - 1] > g_arr[i]) return UINT64_C(0xdeadbeef);
        uint32_t v = g_arr[i];
        for (int k = 0; k < 4; ++k) {
            crc ^= (v >> (k * 8)) & 0xffu;
            for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    // Floating-point dot product
    double acc = 0.0;
    for (int i = 0; i < 64; ++i) {
        double x = (double)(int32_t)(g_arr[i] & 0x3ffu) * 0.25;
        double y = (double)(int32_t)(g_arr[i + 64] & 0x3ffu) * 0.125;
        acc += x * y;
    }
    uint64_t fbits = 0;
    __builtin_memcpy(&fbits, &acc, 8);
    return ((uint64_t)(~crc) << 32) ^ fbits;
}

#ifndef WASM_GUEST
#include <stdio.h>
int main(void) {
    printf("%016llx\n", (unsigned long long)run_all(0x20261215u));
    return 0;
}
#endif
EOF
    "$zig" cc -target wasm32-freestanding -O2 -DWASM_GUEST -nostdlib -Wl,--no-entry -Wl,--export=run_all \
        "$out/workload.c" -o "$out/workload.wasm"
    cc -std=c11 -O2 "$out/workload.c" -o "$out/native_ref"
    ref_out=$("$out/native_ref")
    printf '  native C ref : %s\n' "$ref_out"

    cat >"$out/runner.c" <<'EOF'
#include "engine/wasm_jit/wasm_jit.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); size_t sz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(sz);
    if (!buf || fread(buf, 1, sz, f) != sz) { fclose(f); free(buf); return 2; }
    fclose(f);
    WasmJitModule mod;
    if (wasm_jit_module_parse(&mod, buf, sz) != 0) return 3;
    size_t jsz = 262144;
    WasmJitCompiled comp;
#if defined(__aarch64__) || defined(__arm64__)
#if defined(__APPLE__)
    uint32_t *jit = mmap(NULL, jsz, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS|MAP_JIT, -1, 0);
    pthread_jit_write_protect_np(0);
#else
    uint32_t *jit = mmap(NULL, jsz, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
#endif
    if (wasm_jit_compile_a64(&mod, jit, jsz / 4, &comp) != 0) return 4;
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(jit, comp.code_bytes);
#else
    mprotect(jit, jsz, PROT_READ|PROT_EXEC);
    __builtin___clear_cache((char *)jit, (char *)jit + comp.code_bytes);
#endif
#else
    uint8_t *jit = mmap(NULL, jsz, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (wasm_jit_compile_x64(&mod, jit, jsz, &comp) != 0) return 4;
#endif
    WasmJitInstance inst;
    if (wasm_jit_instance_init(&inst, &comp, NULL, NULL) != 0) return 5;
    int32_t fn = wasm_jit_module_find_export_func(&mod, "run_all");
    uint64_t args[2] = {0x20261215u, 0};
    if (wasm_jit_call(&inst, (uint32_t)fn, args) != 0) return 6;
    printf("%016llx\n", (unsigned long long)args[0]);
    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    munmap(jit, jsz);
    free(buf);
    return 0;
}
EOF
    if [ "$run_a64" = 1 ]; then
        wj_a64=$(runtime_sources runtime wasm-jit-aarch64)
        # shellcheck disable=SC2086
        cc -std=c11 -D_GNU_SOURCE -O1 -I runtime "$out/runner.c" $wj_a64 -lm -o "$out/run_a64"
        a64_out=$("$out/run_a64" "$out/workload.wasm")
        printf '  AArch64 JIT  : %s\n' "$a64_out"
        test "$a64_out" = "$ref_out"
    fi
    if [ "$run_x64" = 1 ]; then
        wj_x64=$(runtime_sources runtime wasm-jit-x86_64)
        # shellcheck disable=SC2086
        cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -O1 -I runtime "$out/runner.c" $wj_x64 -lm -o "$out/run_x64"
        # shellcheck disable=SC2086
        x64_out=$($x64_runner "$out/run_x64" "$out/workload.wasm")
        printf '  x86-64 JIT   : %s\n' "$x64_out"
        test "$x64_out" = "$ref_out"
    fi
else
    printf '==> [4/4] C -> WASM 3-way parity skipped (zig not found)\n'
fi

printf '==> [5/6] A1 JS/C instrumentor parity & 3-engine VMIAWASM relay\n'
sh tests/arch/wasm_jit_a1_interop.sh

if [ -n "$zig" ] && command -v "$zig" >/dev/null 2>&1; then
    printf '==> [6/6] B1/B2 Cross-arch ELF IR JIT (x86-64 <-> AArch64 + full musl AArch64 ELF)\n'
    ZIG="$zig" sh tests/arch/ir_jit_cross_arch.sh
    ZIG="$zig" sh tests/arch/cross_aarch64_elf_smoke.sh
else
    printf '==> [6/6] B1/B2 Cross-arch ELF IR JIT skipped (zig not found)\n'
fi

printf 'HOST_EMIT_UNIFIED_OK\n'
