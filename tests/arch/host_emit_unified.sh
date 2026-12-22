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
    printf '==> [6/7] B1/B2 Cross-arch ELF IR JIT (x86-64 <-> AArch64 + full musl AArch64 ELF)\n'
    ZIG="$zig" sh tests/arch/ir_jit_cross_arch.sh
    ZIG="$zig" sh tests/arch/cross_aarch64_elf_smoke.sh

    printf '==> [7/7] Multi-core 0xfe Atomics + SIMD128 + W^X (RX) + cmp+br fusion\n'
    cat >"$out/mt_simd.c" <<'EOF'
#include <stdint.h>
#include <wasm_simd128.h>

static volatile uint64_t g_shared64 = 0;
static volatile uint32_t g_u32 = 0;
static volatile uint16_t g_u16 = 0;
static volatile uint8_t  g_u8  = 0;
static float g_fa[16], g_fb[16], g_fc[16];
static int32_t g_ia[16], g_ib[16];

__attribute__((export_name("worker_atomic_add")))
uint32_t worker_atomic_add(uint32_t iters) {
    for (uint32_t i = 0; i < iters; ++i) {
        __atomic_fetch_add(&g_shared64, 1ull, __ATOMIC_SEQ_CST);
    }
    return iters;
}

__attribute__((export_name("read_shared64")))
uint64_t read_shared64(void) {
    return __atomic_load_n(&g_shared64, __ATOMIC_SEQ_CST);
}

__attribute__((export_name("test_atomics_simd")))
uint64_t test_atomics_simd(void) {
    /* 1. All 8/16/32/64-bit 0xfe atomic ops */
    __atomic_store_n(&g_u8, 0x5Au, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_add(&g_u8, 1u, __ATOMIC_SEQ_CST) != 0x5Au || g_u8 != 0x5Bu) return 1;
    uint8_t e8 = 0x5Bu;
    if (!__atomic_compare_exchange_n(&g_u8, &e8, 0xA5u, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) || g_u8 != 0xA5u) return 2;

    __atomic_store_n(&g_u16, 0x1234u, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_xor(&g_u16, 0x00FFu, __ATOMIC_SEQ_CST) != 0x1234u || g_u16 != 0x12CBu) return 3;
    uint16_t e16 = 0x12CBu;
    if (!__atomic_compare_exchange_n(&g_u16, &e16, 0xBEEFu, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) || g_u16 != 0xBEEFu) return 4;

    __atomic_store_n(&g_u32, 100u, __ATOMIC_SEQ_CST);
    if (__atomic_fetch_sub(&g_u32, 30u, __ATOMIC_SEQ_CST) != 100u || g_u32 != 70u) return 5;
    if (__atomic_fetch_or(&g_u32, 0x100u, __ATOMIC_SEQ_CST) != 70u || g_u32 != 326u) return 6;
    if (__atomic_fetch_and(&g_u32, 0xFFu, __ATOMIC_SEQ_CST) != 326u || g_u32 != 70u) return 7;
    if (__atomic_exchange_n(&g_u32, 999u, __ATOMIC_SEQ_CST) != 70u || g_u32 != 999u) return 8;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    /* 2. SIMD128 f32x4 + i32x4 + bitselect */
    for (int i = 0; i < 16; ++i) {
        g_fa[i] = (float)(i + 1) * 0.5f;
        g_fb[i] = (float)(16 - i) * 0.25f;
        g_ia[i] = (i * 11) - 50;
        g_ib[i] = (i * 7) - 30;
    }
    v128_t va = wasm_f32x4_splat(1.5f);
    v128_t acc = wasm_i32x4_splat(0);
    for (int i = 0; i < 16; i += 4) {
        v128_t x = wasm_v128_load(&g_fa[i]);
        v128_t y = wasm_v128_load(&g_fb[i]);
        wasm_v128_store(&g_fc[i], wasm_f32x4_add(wasm_f32x4_mul(va, x), y));
        v128_t a = wasm_v128_load(&g_ia[i]);
        v128_t b = wasm_v128_load(&g_ib[i]);
        acc = wasm_i32x4_add(acc, wasm_v128_xor(wasm_i32x4_mul(a, b), wasm_i32x4_min(a, b)));
    }
    int32_t isum = wasm_i32x4_extract_lane(acc, 0) + wasm_i32x4_extract_lane(acc, 1) +
                   wasm_i32x4_extract_lane(acc, 2) + wasm_i32x4_extract_lane(acc, 3);
    uint32_t fsum = 0;
    for (int i = 0; i < 16; ++i) fsum += (uint32_t)(g_fc[i] * 8.0f);

    /* 3. cmp+br_if/if fusion & constant shift edge cases */
    int32_t lo = -2147483647 - 1, hi = 2147483647;
    if (!(lo < hi) || (lo > hi) || ((uint32_t)lo < (uint32_t)hi)) return 9;
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15);
    for (int i = 0; i < 1000; ++i) {
        h = h * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        h ^= (h >> 33);
    }
    return h ^ ((uint64_t)(uint32_t)isum << 32) ^ (uint64_t)fsum;
}
EOF
    "$zig" cc -target wasm32-freestanding -O2 -matomics -mbulk-memory -msimd128 \
        -fno-vectorize -fno-slp-vectorize -nostdlib -Wl,--no-entry \
        -Wl,--export=test_atomics_simd,--export=worker_atomic_add,--export=read_shared64 \
        "$out/mt_simd.c" -o "$out/mt_simd.wasm"

    cat >"$out/mt_simd_runner.c" <<'EOF'
#include "engine/wasm_jit/wasm_jit.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <libkern/OSCacheControl.h>
#endif

typedef struct {
    const WasmJitInstance *tmpl;
    uint32_t fn;
    uint32_t iters;
    int rc;
} ThrArg;

static void *thr_fn(void *p) {
    ThrArg *a = (ThrArg *)p;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(1);
#endif
    WasmJitInstance li = *a->tmpl;
    uint64_t *stk = (uint64_t *)calloc(4096, sizeof(uint64_t));
    li.stack = stk;
    li.sp = stk;
    li.stack_end = stk + 4096;
    uint64_t args[2] = {a->iters, 0};
    a->rc = wasm_jit_call(&li, a->fn, args);
    free(stk);
    return NULL;
}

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
    if (mprotect(jit, jsz, PROT_READ|PROT_EXEC) != 0) return 4;
    __builtin___clear_cache((char *)jit, (char *)jit + comp.code_bytes);
#endif
#else
    /* Strict W^X: map RW, compile, then flip to RX */
    uint8_t *jit = mmap(NULL, jsz, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (wasm_jit_compile_x64(&mod, jit, jsz, &comp) != 0) return 4;
    if (mprotect(jit, jsz, PROT_READ|PROT_EXEC) != 0) return 4;
#endif
    WasmJitInstance inst;
    if (wasm_jit_instance_init(&inst, &comp, NULL, NULL) != 0) return 5;
    int32_t fn_test = wasm_jit_module_find_export_func(&mod, "test_atomics_simd");
    int32_t fn_add = wasm_jit_module_find_export_func(&mod, "worker_atomic_add");
    int32_t fn_rd = wasm_jit_module_find_export_func(&mod, "read_shared64");
    if (fn_test < 0 || fn_add < 0 || fn_rd < 0) return 6;

    uint64_t args[2] = {0, 0};
    if (wasm_jit_call(&inst, (uint32_t)fn_test, args) != 0) return 7;
    uint64_t hash = args[0];

    pthread_t th[4];
    ThrArg ta[4];
    for (int i = 0; i < 4; ++i) {
        ta[i] = (ThrArg){.tmpl = &inst, .fn = (uint32_t)fn_add, .iters = 50000u, .rc = -1};
        if (pthread_create(&th[i], NULL, thr_fn, &ta[i]) != 0) return 8;
    }
    for (int i = 0; i < 4; ++i) {
        pthread_join(th[i], NULL);
        if (ta[i].rc != 0) return 9;
    }
    args[0] = 0;
    if (wasm_jit_call(&inst, (uint32_t)fn_rd, args) != 0) return 10;
    if (args[0] != 200000ull) {
        fprintf(stderr, "atomic sum mismatch: %llu != 200000\n", (unsigned long long)args[0]);
        return 11;
    }
    printf("%016llx mt_sum=%llu\n", (unsigned long long)hash, (unsigned long long)args[0]);
    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    munmap(jit, jsz);
    free(buf);
    return 0;
}
EOF
    mt_a64_out=""
    mt_x64_out=""
    if [ "$run_a64" = 1 ]; then
        wj_a64=$(runtime_sources runtime wasm-jit-aarch64)
        # shellcheck disable=SC2086
        cc -std=c11 -D_GNU_SOURCE -O1 -pthread -I runtime "$out/mt_simd_runner.c" $wj_a64 -lm -o "$out/mt_simd_a64"
        mt_a64_out=$("$out/mt_simd_a64" "$out/mt_simd.wasm")
        printf '  AArch64 MT+SIMD+W^X: %s\n' "$mt_a64_out"
    fi
    if [ "$run_x64" = 1 ]; then
        wj_x64=$(runtime_sources runtime wasm-jit-x86_64)
        # shellcheck disable=SC2086
        cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -O1 -pthread -I runtime "$out/mt_simd_runner.c" $wj_x64 -lm -o "$out/mt_simd_x64"
        # shellcheck disable=SC2086
        mt_x64_out=$($x64_runner "$out/mt_simd_x64" "$out/mt_simd.wasm")
        printf '  x86-64  MT+SIMD+W^X: %s\n' "$mt_x64_out"
    fi
    if [ -n "$mt_a64_out" ] && [ -n "$mt_x64_out" ]; then
        test "$mt_a64_out" = "$mt_x64_out"
    fi

    if [ "$run_a64" = 1 ] || [ "$run_x64" = 1 ]; then
        printf '==> [8/8] Zero-JIT AArch64+x86-64 PIC AOT + v128 ABI + rootfs/pack bundle + cross-arch migration\n'
        aot_srcs=$(runtime_sources runtime wasm32-aot-tool)
        # shellcheck disable=SC2086
        cc -std=c11 -O2 -Wall -Wextra -Werror -I runtime $aot_srcs -lm -o "$out/wasm32_aot"

        cat >"$out/aot_guest.c" <<'EOF'
#include <stdint.h>
#include <wasm_simd128.h>

extern int64_t __vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2,
                              int64_t a3, int64_t a4, int64_t a5)
    __attribute__((import_module("vmia"), import_name("syscall")));

static int32_t g_a[64];
static int32_t g_b[64];

__attribute__((noinline))
static v128_t vec_fma_step(v128_t acc, v128_t a, v128_t b, int32_t bias) {
    v128_t prod = wasm_i32x4_mul(a, b);
    v128_t bv = wasm_i32x4_splat(bias);
    return wasm_i32x4_add(wasm_i32x4_add(acc, prod), bv);
}

__attribute__((noinline))
static uint32_t fib(uint32_t n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}

static void write_u64_hex(uint64_t v) {
    char buf[18];
    const char *hex = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) buf[i] = hex[(v >> ((15 - i) * 4)) & 0xfu];
    buf[16] = '\n';
    (void)__vmia_syscall(64, 1, (int64_t)(uintptr_t)buf, 17, 0, 0, 0);
}

void _start(void) {
    for (int i = 0; i < 64; ++i) {
        g_a[i] = i * 5 - 100;
        g_b[i] = (i ^ 0x15) + 3;
    }
    v128_t acc = wasm_i32x4_splat(0);
    for (int i = 0; i < 64; i += 4) {
        v128_t va = wasm_v128_load(&g_a[i]);
        v128_t vb = wasm_v128_load(&g_b[i]);
        acc = vec_fma_step(acc, va, vb, i + 7);
    }
    uint64_t s1 = (uint64_t)(uint32_t)(wasm_i32x4_extract_lane(acc, 0) + wasm_i32x4_extract_lane(acc, 1) +
                                       wasm_i32x4_extract_lane(acc, 2) + wasm_i32x4_extract_lane(acc, 3));
    write_u64_hex(s1); /* checkpoint boundary */
    uint64_t s2 = s1 ^ ((uint64_t)fib(20) << 32) ^ UINT64_C(0x9e3779b97f4a7c15);
    write_u64_hex(s2);
    (void)__vmia_syscall(94, 0, 0, 0, 0, 0, 0);
}
EOF
        "$zig" cc -target wasm32-freestanding -O2 -msimd128 -nostdlib \
            -Wl,--entry=_start -Wl,--export=_start \
            "$out/aot_guest.c" -o "$out/aot_guest.wasm"
        "$out/wasm32_aot" --arch aarch64 --guard-pages "$out/aot_guest.wasm" "$out/aot_guest_a64.S" aot_guest
        "$out/wasm32_aot" --arch x86_64 --guard-pages "$out/aot_guest.wasm" "$out/aot_guest_x64.S" aot_guest

        cat >"$out/aot_vm_runner.c" <<'EOF'
#include "engine/wasm32/wasm32_vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef USE_AOT_BUNDLE
extern const Wasm32AotBundle w32root_aot_bundle;
#elif defined(USE_AOT_MODULE)
extern const Wasm32AotModule aot_guest_aot_module;
#endif

typedef struct {
    const char *snap_out;
    int writes;
    int snap_taken;
    uint8_t *arena;
    size_t arena_cap;
} Ctx;

static uint8_t *mem_reserve_cb(void *c, size_t *out_rsv) {
    (void)c;
    size_t sz = (size_t)8ULL << 30;
    void *p = mmap(NULL, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    *out_rsv = sz;
    return (uint8_t *)p;
}
static int mem_commit_cb(void *c, uint8_t *base, size_t old_b, size_t new_b) {
    (void)c;
    return new_b <= old_b ? 0 : mprotect(base + old_b, new_b - old_b, PROT_READ | PROT_WRITE);
}
static void mem_release_cb(void *c, uint8_t *base, size_t rsv) {
    (void)c;
    if (base && rsv) munmap(base, rsv);
}
static int jit_guarded_cb(void *c, int (*fn)(void *), void *arg, uint8_t *m, size_t r) {
    (void)c; (void)m; (void)r;
    return fn(arg);
}
static int64_t sys_cb(void *c, Wasm32Vm *vm, int64_t nr, int64_t a0, int64_t a1, int64_t a2,
                      int64_t a3, int64_t a4, int64_t a5, int *exited, int *ecode) {
    Ctx *g = (Ctx *)c; (void)a3; (void)a4; (void)a5;
    size_t mb = 0; uint8_t *mem = wasm32_vm_memory(vm, &mb);
    if (nr == 64) { if (a0 == 1 && a2 > 0) g->writes++; return write((int)a0, mem + a1, (size_t)a2); }
    if (nr == 93 || nr == 94) { *exited = 1; *ecode = (int)(a0 & 0xff); return 0; }
    return -38;
}
static int chk_snap(void *c, int *exit_after) {
    Ctx *g = (Ctx *)c;
    if (g->snap_out && !g->snap_taken && g->writes >= 1) { g->snap_taken = 1; *exit_after = 1; return 1; }
    return 0;
}
static void on_snap(void *c, const uint8_t *b, size_t n) {
    Ctx *g = (Ctx *)c;
    FILE *f = fopen(g->snap_out, "wb");
    if (f) { fwrite(b, 1, n, f); fclose(f); }
}
#if !defined(USE_AOT_MODULE) && !defined(USE_AOT_BUNDLE)
static void wb(void *c) { Ctx *g = (Ctx *)c; mprotect(g->arena, g->arena_cap, PROT_READ | PROT_WRITE); }
static void we(void *c, void *p, size_t l) { Ctx *g = (Ctx *)c; (void)p; (void)l; mprotect(g->arena, g->arena_cap, PROT_READ | PROT_EXEC); }
#endif

static uint8_t *rd_all(const char *p, size_t *out_sz) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); size_t sz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc(sz ? sz : 1);
    if (b && sz) (void)fread(b, 1, sz, f);
    fclose(f);
    *out_sz = sz;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *mode = argv[1];
    size_t sz = 0;
    uint8_t *buf = NULL;
    if (strcmp(argv[2], "-") != 0) {
        buf = rd_all(argv[2], &sz);
        if (!buf) return 2;
    }
    Ctx ctx = {0};
    if (strcmp(mode, "snap") == 0 && argc >= 4) ctx.snap_out = argv[3];
    Wasm32HostOps ops = {
        .ctx = &ctx, .syscall = sys_cb,
        .mem_reserve = mem_reserve_cb, .mem_commit = mem_commit_cb,
        .mem_release = mem_release_cb, .jit_call_guarded = jit_guarded_cb,
        .check_snapshot = ctx.snap_out ? chk_snap : NULL,
        .on_snapshot = ctx.snap_out ? on_snap : NULL,
    };
#if !defined(USE_AOT_MODULE) && !defined(USE_AOT_BUNDLE)
    ctx.arena_cap = 8u << 20;
    ctx.arena = (uint8_t *)mmap(NULL, ctx.arena_cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ops.jit_code_base = ctx.arena;
    ops.jit_code_cap = ctx.arena_cap;
    ops.jit_write_begin = wb;
    ops.jit_write_end = we;
#endif
    Wasm32Vm *vm = wasm32_vm_create(&ops);
#ifdef USE_AOT_BUNDLE
    if (wasm32_vm_register_aot_bundle(vm, &w32root_aot_bundle) != 0) return 3;
    wasm32_vm_set_main_path(vm, "/bin/app");
#elif defined(USE_AOT_MODULE)
    if (wasm32_vm_register_aot_named(vm, "extra.so", &aot_guest_aot_module) != 0) return 3;
    if (wasm32_vm_register_aot_named(vm, "main", &aot_guest_aot_module) != 0) return 3;
#endif
    char err[256] = {0};
    int rc = (strcmp(mode, "restore") == 0)
        ? wasm32_vm_restore_and_run(vm, buf, sz, err, sizeof(err))
        : wasm32_vm_run(vm, buf, sz, 1, err, sizeof(err));
    if (err[0]) fprintf(stderr, "[AOT-ERR] %s\n", err);
    wasm32_vm_destroy(vm);
    if (ctx.arena) munmap(ctx.arena, ctx.arena_cap);
    free(buf);
    return rc;
}
EOF
        ew32=$(runtime_sources runtime engine-wasm32-core)
        aot_a64_ref=""
        aot_x64_ref=""
        if [ "$run_a64" = 1 ]; then
            cc -c "$out/aot_guest_a64.S" -o "$out/aot_guest_a64.o"
            if command -v otool >/dev/null 2>&1; then
                otool -l "$out/aot_guest_a64.o" | grep -A 8 "sectname __text" | grep -q "nreloc 0"
            fi
            w32_a64=$(runtime_sources runtime wasm32-jit-aarch64)
            # shellcheck disable=SC2086
            cc -std=c11 -D_GNU_SOURCE -DUSE_AOT_MODULE -O2 -I runtime \
                "$out/aot_vm_runner.c" "$out/aot_guest_a64.o" $ew32 $w32_a64 -lm -o "$out/aot_runner_a64"
            aot_a64_ref=$("$out/aot_runner_a64" run "$out/aot_guest.wasm" | tr '\n' ' ')
            printf '  AArch64 Zero-JIT AOT (v128 ABI, nreloc=0): %s\n' "$aot_a64_ref"
        fi
        if [ "$run_x64" = 1 ]; then
            # shellcheck disable=SC2086
            cc $x64_cc_flags -c "$out/aot_guest_x64.S" -o "$out/aot_guest_x64.o"
            if command -v otool >/dev/null 2>&1; then
                otool -l "$out/aot_guest_x64.o" | grep -A 8 "sectname __text" | grep -q "nreloc 0"
            elif command -v readelf >/dev/null 2>&1; then
                ! readelf -r "$out/aot_guest_x64.o" | grep -q "Relocation section '.rela.text'"
            fi
            w32_x64=$(runtime_sources runtime wasm32-jit-x86_64)
            # shellcheck disable=SC2086
            cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -DUSE_AOT_MODULE -O2 -I runtime \
                "$out/aot_vm_runner.c" "$out/aot_guest_x64.o" $ew32 $w32_x64 -lm -o "$out/aot_runner_x64"
            # shellcheck disable=SC2086
            aot_x64_ref=$($x64_runner "$out/aot_runner_x64" run "$out/aot_guest.wasm" | tr '\n' ' ')
            printf '  x86-64  Zero-JIT AOT (v128 ABI, nreloc=0): %s\n' "$aot_x64_ref"
        fi
        if [ -n "$aot_a64_ref" ] && [ -n "$aot_x64_ref" ]; then
            test "$aot_a64_ref" = "$aot_x64_ref"
            # Bidirectional Zero-JIT AArch64 AOT <-> Zero-JIT x86-64 AOT live migration!
            p1=$("$out/aot_runner_a64" snap "$out/aot_guest.wasm" "$out/aot_fwd.snap")
            # shellcheck disable=SC2086
            p2=$($x64_runner "$out/aot_runner_x64" restore "$out/aot_fwd.snap")
            fwd_out=$(printf '%s %s ' "$p1" "$p2")
            test "$fwd_out" = "$aot_a64_ref"
            # shellcheck disable=SC2086
            q1=$($x64_runner "$out/aot_runner_x64" snap "$out/aot_guest.wasm" "$out/aot_rev.snap")
            q2=$("$out/aot_runner_a64" restore "$out/aot_rev.snap")
            rev_out=$(printf '%s %s ' "$q1" "$q2")
            test "$rev_out" = "$aot_a64_ref"
            printf '  Cross-arch Zero-JIT AArch64 AOT <-> x86-64 AOT migration: EXACT MATCH (%s)\n' "$aot_a64_ref"
        fi

        # Rootfs directory & ELFROOT3 pack batch AOT bundle test
        mkdir -p "$out/w32_root/bin" "$out/w32_root/lib" "$out/w32_root/etc"
        cp "$out/aot_guest.wasm" "$out/w32_root/bin/app"
        cp "$out/mt_simd.wasm" "$out/w32_root/lib/libmt.wasm"
        printf 'vmia-wasm32-rootfs\n' >"$out/w32_root/etc/motd"
        bundle_arch="x86_64"
        bundle_cc_flags="$x64_cc_flags"
        bundle_runner="$x64_runner"
        bundle_w32=$(runtime_sources runtime wasm32-jit-x86_64)
        bundle_ref="$aot_x64_ref"
        if [ "$run_a64" = 1 ]; then
            bundle_arch="aarch64"
            bundle_cc_flags=""
            bundle_runner=""
            bundle_w32=$(runtime_sources runtime wasm32-jit-aarch64)
            bundle_ref="$aot_a64_ref"
        fi
        "$out/wasm32_aot" --arch "$bundle_arch" --guard-pages --rootfs "$out/w32_root" "$out/rootfs_dir.S" w32root
        if command -v python3 >/dev/null 2>&1; then
            python3 runtime/tools/pack_rootfs.py "$out/w32_root" "$out/w32_root.pack"
            "$out/wasm32_aot" --arch "$bundle_arch" --guard-pages --pack "$out/w32_root.pack" "$out/rootfs_pack.S" w32root
            bundle_s="$out/rootfs_pack.S"
            bundle_kind="ELFROOT3 pack"
        else
            bundle_s="$out/rootfs_dir.S"
            bundle_kind="rootfs dir"
        fi
        # shellcheck disable=SC2086
        cc $bundle_cc_flags -c "$bundle_s" -o "$out/rootfs_bundle.o"
        # shellcheck disable=SC2086
        cc $bundle_cc_flags -std=c11 -D_GNU_SOURCE -DUSE_AOT_BUNDLE -O2 -I runtime \
            "$out/aot_vm_runner.c" "$out/rootfs_bundle.o" $ew32 $bundle_w32 -lm -o "$out/aot_bundle_runner"
        # Run directly from bundle (raw_wasm = NULL, zero JIT!)
        # shellcheck disable=SC2086
        bundle_out=$($bundle_runner "$out/aot_bundle_runner" run - | tr '\n' ' ')
        test "$bundle_out" = "$bundle_ref"
        printf '  Rootfs %s batch AOT bundle (%s, 2 modules, zero-JIT): EXACT MATCH (%s)\n' \
            "$bundle_kind" "$bundle_arch" "$bundle_out"

        printf '==> [9/9] Real-world C libraries (Mbed TLS + Zstd, 67 funcs) rootfs.pack AOT + live migration\n'
        sh tests/arch/wasm32_realworld_aot_ci.sh "$out/realworld"
    fi
else
    printf '==> [6/7] B1/B2 Cross-arch ELF IR JIT skipped (zig not found)\n'
fi

printf 'HOST_EMIT_UNIFIED_OK\n'
