#!/bin/sh
# End-to-end verification for Path B1 (refactor/56-host-emit.md):
#   Cross-architecture native IR JIT (arch/ir/ir_jit.{h,c}):
#     1. x86-64 host running REAL AArch64 Linux ELFs (-O0 and -O2) via aarch64/lift.c -> ir_x64_emit
#     2. AArch64 host running REAL x86-64 Linux ELFs (-O0 and -O2) via x86_64/lift.c -> ir_a64_emit
#   Both directions verify:
#     - LOCKSTEP PER-BLOCK DIFFERENTIAL ORACLE: after EVERY basic block, compares IrExit and
#       full architectural CPU state (all GPRs, SP, PC, flags, FP/SIMD regs) bit-for-bit against
#       ir_interp_exec()!
#     - Comprehensive ISA torture workload: 8/16/32/64/128-bit signed/unsigned math, mulh/div/rem,
#       clz/ctz/bswap, unaligned loads/stores, sign/zero extensions, switch jump tables, indirect
#       function pointer calls, recursion, IEEE-754 float/double (NaN/-0.0/Inf/conv), QuickSort,
#       CRC32, and 8x8 MatMul.
#     - Self-Modifying Code (SMC) invalidation & re-compilation test.
#     - Exact IR_EXIT_FAULT (unmapped memory access) state parity vs ir_interp_exec().
#     - Tiny-arena (8 KiB) forced arena-flush stress test.
#     - Strict ASan+UBSan (AArch64) and UBSan (x86-64).
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

os=$(uname -s)
arch=$(uname -m)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "ir_jit_cross_arch: zig not found (set ZIG=...)" >&2
    exit 1
fi

# ---- 1. Comprehensive ISA torture C workload -> AArch64 & x86-64 ELFs (-O0 and -O2) ----
cat >"$out/workload.c" <<'EOF'
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#define __MM_MALLOC_H
#define _MM_MALLOC_H_INCLUDED
#include <immintrin.h>
#endif

static long sys_write(int fd, const void *buf, size_t len) {
#if defined(__aarch64__)
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = (long)len;
    register long x8 __asm__("x8") = 64;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
#elif defined(__x86_64__)
    long ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(1L), "D"((long)fd), "S"(buf), "d"(len)
                     : "rcx", "r11", "memory");
    return ret;
#endif
}

__attribute__((noreturn)) static void sys_exit_group(int code) {
#if defined(__aarch64__)
    register long x0 __asm__("x0") = code;
    register long x8 __asm__("x8") = 94;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
#elif defined(__x86_64__)
    __asm__ volatile("syscall" : : "a"(231L), "D"((long)code) : "rcx", "r11", "memory");
#endif
    for (;;) {}
}

static uint64_t mix64(uint64_t h, uint64_t v) {
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h;
}

__attribute__((noinline)) static uint64_t fn_add(uint64_t a, uint64_t b) { return a + b * 3u; }
__attribute__((noinline)) static uint64_t fn_xor(uint64_t a, uint64_t b) { return (a ^ b) + (a >> 5); }
__attribute__((noinline)) static uint64_t fn_mul(uint64_t a, uint64_t b) { return a * (b | 1u); }
__attribute__((noinline)) static uint64_t fn_rot(uint64_t a, uint64_t b) {
    unsigned s = (unsigned)(b & 63u);
    return s ? ((a << s) | (a >> (64u - s))) : a;
}

typedef uint64_t (*BinFn)(uint64_t, uint64_t);

__attribute__((noinline)) static uint64_t dense_switch(uint32_t k, uint64_t x) {
    switch (k & 15u) {
    case 0:  return x + 1;
    case 1:  return x * 3 + 7;
    case 2:  return x ^ UINT64_C(0x55aa55aa55aa55aa);
    case 3:  return (x << 5) | (x >> 59);
    case 4:  return x - 12345;
    case 5:  return (uint64_t)((int64_t)x >> 7);
    case 6:  return (uint64_t)(uint32_t)__builtin_bswap32((uint32_t)x);
    case 7:  return __builtin_bswap64(x);
    case 8:  return (x & 0xff) ? (uint64_t)__builtin_ctzll(x) : 64u;
    case 9:  return x ? (uint64_t)__builtin_clzll(x) : 64u;
    case 10: return (uint64_t)((int64_t)x / 17);
    case 11: return (uint64_t)((int64_t)x % 17);
    case 12: return x / 19u;
    case 13: return x % 19u;
    case 14: return (uint64_t)(((unsigned __int128)x * UINT64_C(0x100000001b3)) >> 64);
    default: return (uint64_t)(((__int128)(int64_t)x * (__int128)(int64_t)-987654321LL) >> 64);
    }
}

__attribute__((noinline)) static uint64_t ras_mut_b(uint32_t depth, uint64_t acc);

__attribute__((noinline)) static uint64_t ras_leaf_0(uint64_t x) { return (x ^ UINT64_C(0x517cc1b727220a95)) + 11u; }
__attribute__((noinline)) static uint64_t ras_leaf_1(uint64_t x) { return (x * 1315423911u) ^ (x >> 13); }

__attribute__((noinline)) static uint64_t ras_mut_a(uint32_t depth, uint64_t acc) {
    uint64_t (* const fn)(uint64_t) = (depth & 1u) ? ras_leaf_1 : ras_leaf_0;
    uint64_t v = fn(acc + depth);
    if (depth == 0) return v;
    // Depth 24 exceeds the 16-entry circular RAS, testing wrap-around + fallback seamlessly.
    return ras_mut_b(depth - 1u, v) ^ (v >> 7);
}

__attribute__((noinline)) static uint64_t ras_mut_b(uint32_t depth, uint64_t acc) {
    uint64_t v = ras_leaf_0(acc ^ ((uint64_t)depth * 0x9e37u));
    if (depth == 0) return v;
    return ras_mut_a(depth - 1u, v + 0x1234u) + (v & 0xffffu);
}

__attribute__((noinline)) static uint64_t test_simd_and_ras_torture(void) {
    uint64_t h = UINT64_C(0x243f6a8885a308d3);
    for (uint32_t r = 0; r < 4; ++r) {
        h = mix64(h, ras_mut_a(24u, h ^ r));
    }
#if defined(__x86_64__)
    _Alignas(32) static const uint8_t b_a[32] = {
        0x00, 0x01, 0x7e, 0x7f, 0x80, 0x81, 0xfe, 0xff, 0x10, 0x20, 0x40, 0x7f, 0x80, 0x90, 0xc0, 0xff,
        0xff, 0x80, 0x7f, 0x00, 0x55, 0xaa, 0x12, 0x34, 0x81, 0x7e, 0x01, 0xfe, 0x7f, 0x80, 0x33, 0xcc,
    };
    _Alignas(32) static const uint8_t b_b[32] = {
        0x00, 0xff, 0x01, 0x7f, 0x80, 0x7f, 0x02, 0xff, 0x0f, 0x10, 0x80, 0x01, 0xff, 0x81, 0x40, 0x01,
        0x01, 0x80, 0x7f, 0xff, 0xaa, 0x55, 0xf0, 0x0f, 0x80, 0x7f, 0xff, 0x02, 0x01, 0xfe, 0x66, 0x99,
    };
    _Alignas(32) static const uint8_t shuf_idx[32] = {
        0, 15, 7, 0x10, 0x1f, 0x7f, 0x80, 0xff, 3, 12, 0x8f, 1, 8, 4, 0x22, 11,
        15, 0, 0x80, 2, 0x11, 9, 0xfe, 5, 14, 6, 0x40, 10, 13, 0x99, 1, 3,
    };
    __m256i va = _mm256_load_si256((const __m256i *)b_a);
    __m256i vb = _mm256_load_si256((const __m256i *)b_b);
    __m256i vi = _mm256_load_si256((const __m256i *)shuf_idx);
    __m256i acc = _mm256_setzero_si256();

    acc = _mm256_xor_si256(acc, _mm256_adds_epi8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_adds_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_subs_epi8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_subs_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_adds_epu8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_adds_epu16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_subs_epu8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_subs_epu16(va, vb));

    acc = _mm256_xor_si256(acc, _mm256_cmpgt_epi8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_cmpgt_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_cmpgt_epi32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_cmpgt_epi64(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_cmpeq_epi64(va, vb));

    acc = _mm256_xor_si256(acc, _mm256_min_epi8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_min_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_min_epi32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epi8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epi32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_min_epu8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_min_epu16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_min_epu32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epu8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epu16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_max_epu32(va, vb));

    acc = _mm256_xor_si256(acc, _mm256_mullo_epi16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_mullo_epi32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_mul_epu32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_mul_epi32(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_abs_epi8(va));
    acc = _mm256_xor_si256(acc, _mm256_abs_epi16(va));
    acc = _mm256_xor_si256(acc, _mm256_abs_epi32(va));
    acc = _mm256_xor_si256(acc, _mm256_avg_epu8(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_avg_epu16(va, vb));
    acc = _mm256_xor_si256(acc, _mm256_shuffle_epi8(va, vi));
    acc = _mm256_xor_si256(acc, _mm256_permute4x64_epi64(va, 0x1b));
    acc = _mm256_xor_si256(acc, _mm256_permute4x64_epi64(vb, 0x78));
    acc = _mm256_xor_si256(acc, _mm256_blend_epi32(va, vb, 0xa5));
    acc = _mm256_xor_si256(acc, _mm256_blendv_epi8(va, vb, vi));

    __m128i xlo = _mm256_castsi256_si128(va);
    acc = _mm256_xor_si256(acc, _mm256_cvtepu8_epi16(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepu8_epi32(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepu8_epi64(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepu16_epi32(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepu16_epi64(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepu32_epi64(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi8_epi16(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi8_epi32(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi8_epi64(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi16_epi32(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi16_epi64(xlo));
    acc = _mm256_xor_si256(acc, _mm256_cvtepi32_epi64(xlo));

    // AVX 256-bit floating-point conversions, blends, min/max (±0.0 + NaN), and cmp predicates 0..7:
    __m256 fcv = _mm256_cvtepi32_ps(_mm256_set_epi32(-2147483647, 123456789, -42, 0, 1, -1, 65536, 9999999));
    __m256d dcv = _mm256_cvtepi32_pd(_mm_set_epi32(-2147483647 - 1, 2147483647, -1, 0));
    float nanf; uint32_t nanbits = 0x7fc00123u; __builtin_memcpy(&nanf, &nanbits, 4);
    __m256 fp_a = _mm256_set_ps(nanf, -0.0f, +0.0f, 3.5f, -2.25f, 1e-40f, 100.0f, -100.0f);
    __m256 fp_b = _mm256_set_ps(1.0f, +0.0f, -0.0f, 3.5f, 4.75f,  2.0f,  -50.0f,  50.0f);
    __m256 fmin1 = _mm256_min_ps(fp_a, fp_b);
    __m256 fmax1 = _mm256_max_ps(fp_a, fp_b);
    __m256 fbl   = _mm256_blendv_ps(fcv, fmin1, fp_a);
    __m256 fpm   = _mm256_permute_ps(fmax1, 0x39);
    __m256 fcmp0 = _mm256_cmp_ps(fp_a, fp_b, 0);
    __m256 fcmp1 = _mm256_cmp_ps(fp_a, fp_b, 1);
    __m256 fcmp2 = _mm256_cmp_ps(fp_a, fp_b, 2);
    __m256 fcmp4 = _mm256_cmp_ps(fp_a, fp_b, 4);
    __m256 fcmp5 = _mm256_cmp_ps(fp_a, fp_b, 5);
    __m256 fcmp6 = _mm256_cmp_ps(fp_a, fp_b, 6);
    __m256 ord_a = _mm256_set_ps(-0.0f, +0.0f, 1.5f, -3.5f, 8.0f, 8.0f, -12.0f, 0.25f);
    __m256 ord_b = _mm256_set_ps(+0.0f, -0.0f, 2.5f, -4.5f, 8.0f, 9.0f,  12.0f, 0.25f);
    __m256 omin  = _mm256_min_ps(ord_a, ord_b);
    __m256 omax  = _mm256_max_ps(ord_a, ord_b);
    __m256 ocmp1 = _mm256_cmp_ps(ord_a, ord_b, 1);
    __m256 ocmp5 = _mm256_cmp_ps(ord_a, ord_b, 5);
    __m256d dp_a = _mm256_set_pd(-0.0, +0.0, 2.5, -7.5);
    __m256d dp_b = _mm256_set_pd(+0.0, -0.0, 2.5,  1.25);
    __m256d dres = _mm256_blendv_pd(_mm256_min_pd(dp_a, dp_b), _mm256_max_pd(dp_a, dcv),
                                    _mm256_permute4x64_pd(_mm256_cmp_pd(dp_a, dp_b, 2), 0x4e));

    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fbl));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fpm));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp0));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp1));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp2));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp4));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp5));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(fcmp6));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(omin));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(omax));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(ocmp1));
    acc = _mm256_xor_si256(acc, _mm256_castps_si256(ocmp5));
    acc = _mm256_xor_si256(acc, _mm256_castpd_si256(dres));

    _Alignas(32) uint64_t out_q[4];
    _mm256_store_si256((__m256i *)out_q, acc);
    for (int k = 0; k < 4; ++k) h = mix64(h, out_q[k]);
#elif defined(__aarch64__)
    static const uint8_t b_a[16] = {0x00, 0x01, 0x7e, 0x7f, 0x80, 0x81, 0xfe, 0xff, 0x10, 0x40, 0x7f, 0x80, 0x90, 0xc0, 0x55, 0xaa};
    static const uint8_t b_b[16] = {0x00, 0xff, 0x01, 0x7f, 0x80, 0x7f, 0x02, 0xff, 0x0f, 0x80, 0x01, 0xff, 0x81, 0x40, 0xaa, 0x55};
    static const uint8_t tbl_i[16] = {0, 15, 7, 16, 17, 31, 127, 128, 255, 3, 12, 143, 1, 8, 4, 11};
    uint8x16_t ua = vld1q_u8(b_a), ub = vld1q_u8(b_b), ui = vld1q_u8(tbl_i);
    int8x16_t sa = vreinterpretq_s8_u8(ua), sb = vreinterpretq_s8_u8(ub);
    int16x8_t sa16 = vreinterpretq_s16_u8(ua), sb16 = vreinterpretq_s16_u8(ub);
    uint16x8_t ua16 = vreinterpretq_u16_u8(ua), ub16 = vreinterpretq_u16_u8(ub);
    int32x4_t sa32 = vreinterpretq_s32_u8(ua), sb32 = vreinterpretq_s32_u8(ub);
    uint32x4_t ua32 = vreinterpretq_u32_u8(ua), ub32 = vreinterpretq_u32_u8(ub);
    int64x2_t sa64 = vreinterpretq_s64_u8(ua), sb64 = vreinterpretq_s64_u8(ub);

    uint8x16_t acc = veorq_u8(vqaddq_u8(ua, ub), vqsubq_u8(ua, ub));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vqaddq_s8(sa, sb)));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vqsubq_s8(sa, sb)));
    acc = veorq_u8(acc, vreinterpretq_u8_u16(vqaddq_u16(ua16, ub16)));
    acc = veorq_u8(acc, vreinterpretq_u8_u16(vqsubq_u16(ua16, ub16)));
    acc = veorq_u8(acc, vreinterpretq_u8_s16(vqaddq_s16(sa16, sb16)));
    acc = veorq_u8(acc, vreinterpretq_u8_s16(vqsubq_s16(sa16, sb16)));
    acc = veorq_u8(acc, vcgtq_s8(sa, sb));
    acc = veorq_u8(acc, vcgeq_s8(sa, sb));
    acc = veorq_u8(acc, vreinterpretq_u8_u16(vcgtq_s16(sa16, sb16)));
    acc = veorq_u8(acc, vreinterpretq_u8_u32(vcgtq_s32(sa32, sb32)));
    acc = veorq_u8(acc, vreinterpretq_u8_u64(vcgtq_s64(sa64, sb64)));
    acc = veorq_u8(acc, vreinterpretq_u8_u64(vceqq_u64(vreinterpretq_u64_s64(sa64), vreinterpretq_u64_s64(sb64))));
    acc = veorq_u8(acc, vminq_u8(ua, ub));
    acc = veorq_u8(acc, vmaxq_u8(ua, ub));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vminq_s8(sa, sb)));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vmaxq_s8(sa, sb)));
    acc = veorq_u8(acc, vreinterpretq_u8_u16(vminq_u16(ua16, ub16)));
    acc = veorq_u8(acc, vreinterpretq_u8_u16(vmaxq_u16(ua16, ub16)));
    acc = veorq_u8(acc, vreinterpretq_u8_s16(vminq_s16(sa16, sb16)));
    acc = veorq_u8(acc, vreinterpretq_u8_s16(vmaxq_s16(sa16, sb16)));
    acc = veorq_u8(acc, vreinterpretq_u8_u32(vminq_u32(ua32, ub32)));
    acc = veorq_u8(acc, vreinterpretq_u8_u32(vmaxq_u32(ua32, ub32)));
    acc = veorq_u8(acc, vreinterpretq_u8_s32(vminq_s32(sa32, sb32)));
    acc = veorq_u8(acc, vreinterpretq_u8_s32(vmaxq_s32(sa32, sb32)));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vabsq_s8(sa)));
    acc = veorq_u8(acc, vreinterpretq_u8_s16(vabsq_s16(sa16)));
    acc = veorq_u8(acc, vreinterpretq_u8_s32(vabsq_s32(sa32)));
    acc = veorq_u8(acc, vreinterpretq_u8_s8(vnegq_s8(sa)));
    acc = veorq_u8(acc, vqtbl1q_u8(ua, ui));
    acc = veorq_u8(acc, vreinterpretq_u8_s32(vmulq_s32(sa32, sb32)));
    acc = veorq_u8(acc, vreinterpretq_u8_s32(vmull_s16(vget_low_s16(sa16), vget_low_s16(sb16))));
    acc = veorq_u8(acc, vreinterpretq_u8_u32(vmull_high_u16(ua16, ub16)));
    acc = veorq_u8(acc, vreinterpretq_u8_u64(vmull_u32(vget_low_u32(ua32), vget_low_u32(ub32))));
    acc = veorq_u8(acc, vreinterpretq_u8_u64(vmull_high_u32(ua32, ub32)));

    uint64_t out_q[2];
    vst1q_u8((uint8_t *)out_q, acc);
    h = mix64(h, out_q[0]);
    h = mix64(h, out_q[1]);
#endif
    return h;
}

#if defined(__x86_64__)
_Alignas(4096) static uint8_t g_cross_page_buf[8192];

// Executed FIRST in _start() while MXCSR.UE == 0 so per-block lockstep verifies exact 0 -> 1 UE|PE transition
// when all three FMA inputs are normal yet m1 * m2 + add cancels below the normal/subnormal floor!
__attribute__((noinline)) static uint64_t test_fma_cancellation_underflow(void) {
    uint64_t h = UINT64_C(0x736f6d6570736575);
    // Single-precision: (1 + 2^-23) * ((1 - 2^-23) * 2^-125) + (-2^-125) = -2^-171 -> -0.0f with UE=1, PE=1
    __m128 fm1 = _mm_set_ps(1.5f, 0.0f, 2.0f, 1.0f + 0x1p-23f);
    __m128 fm2 = _mm_set_ps(2.0f, 3.5f, 0.0f, (1.0f - 0x1p-23f) * 0x1p-125f);
    __m128 fad = _mm_set_ps(0.5f, 0.0f, -0.0f, -0x1p-125f);
    __m128 fr  = _mm_fmadd_ps(fm1, fm2, fad);
    _Alignas(16) uint32_t fu[4];
    _mm_store_ps((float *)fu, fr);
    if (fu[0] != 0x80000000u) sys_exit_group(90);
    for (int i = 0; i < 4; ++i) h = mix64(h, fu[i]);

    // Double-precision: (1 + 2^-52) * ((1 - 2^-52) * 2^-1021) + (-2^-1021) = -2^-1125 -> -0.0 with UE=1, PE=1
    __m128d dm1 = _mm_set_pd(2.5, 1.0 + 0x1p-52);
    __m128d dm2 = _mm_set_pd(4.0, (1.0 - 0x1p-52) * 0x1p-1021);
    __m128d dad = _mm_set_pd(-10.0, -0x1p-1021);
    __m128d dr  = _mm_fmadd_pd(dm1, dm2, dad);
    _Alignas(16) uint64_t du[2];
    _mm_store_pd((double *)du, dr);
    if (du[0] != UINT64_C(0x8000000000000000)) sys_exit_group(90);
    h = mix64(mix64(h, du[0]), du[1]);
    return h;
}

__attribute__((noinline)) static uint64_t test_fma_crypto_media_torture(void) {
    uint64_t h = UINT64_C(0x646f72616e646f6d);

    // 1. NIST FIPS-197 Appendix C.1 AES-128 known-answer encrypt + AESIMC + decrypt round-trip:
    _Alignas(16) static const uint8_t aes_rk[11][16] = {
        {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f},
        {0xd6,0xaa,0x74,0xfd,0xd2,0xaf,0x72,0xfa,0xda,0xa6,0x78,0xf1,0xd6,0xab,0x76,0xfe},
        {0xb6,0x92,0xcf,0x0b,0x64,0x3d,0xbd,0xf1,0xbe,0x9b,0xc5,0x00,0x68,0x30,0xb3,0xfe},
        {0xb6,0xff,0x74,0x4e,0xd2,0xc2,0xc9,0xbf,0x6c,0x59,0x0c,0xbf,0x04,0x69,0xbf,0x41},
        {0x47,0xf7,0xf7,0xbc,0x95,0x35,0x3e,0x03,0xf9,0x6c,0x32,0xbc,0xfd,0x05,0x8d,0xfd},
        {0x3c,0xaa,0xa3,0xe8,0xa9,0x9f,0x9d,0xeb,0x50,0xf3,0xaf,0x57,0xad,0xf6,0x22,0xaa},
        {0x5e,0x39,0x0f,0x7d,0xf7,0xa6,0x92,0x96,0xa7,0x55,0x3d,0xc1,0x0a,0xa3,0x1f,0x6b},
        {0x14,0xf9,0x70,0x1a,0xe3,0x5f,0xe2,0x8c,0x44,0x0a,0xdf,0x4d,0x4e,0xa9,0xc0,0x26},
        {0x47,0x43,0x87,0x35,0xa4,0x1c,0x65,0xb9,0xe0,0x16,0xba,0xf4,0xae,0xbf,0x7a,0xd2},
        {0x54,0x99,0x32,0xd1,0xf0,0x85,0x57,0x68,0x10,0x93,0xed,0x9c,0xbe,0x2c,0x97,0x4e},
        {0x13,0x11,0x1d,0x7f,0xe3,0x94,0x4a,0x17,0xf3,0x07,0xa7,0x8b,0x4d,0x2b,0x30,0xc5},
    };
    _Alignas(16) static const uint8_t aes_pt[16] = {
        0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
    };
    _Alignas(16) static const uint8_t aes_ct_exp[16] = {
        0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a
    };
    __m128i pt = _mm_load_si128((const __m128i *)aes_pt);
    __m128i st = _mm_xor_si128(pt, _mm_load_si128((const __m128i *)aes_rk[0]));
    for (int r = 1; r <= 9; ++r) st = _mm_aesenc_si128(st, _mm_load_si128((const __m128i *)aes_rk[r]));
    st = _mm_aesenclast_si128(st, _mm_load_si128((const __m128i *)aes_rk[10]));
    _Alignas(16) uint8_t ct_got[16], dec_got[16];
    _mm_store_si128((__m128i *)ct_got, st);
    for (int i = 0; i < 16; ++i) if (ct_got[i] != aes_ct_exp[i]) sys_exit_group(91);

    __m128i dst = _mm_xor_si128(st, _mm_load_si128((const __m128i *)aes_rk[10]));
    for (int r = 9; r >= 1; --r) {
        __m128i dk = _mm_aesimc_si128(_mm_load_si128((const __m128i *)aes_rk[r]));
        dst = _mm_aesdec_si128(dst, dk);
    }
    dst = _mm_aesdeclast_si128(dst, _mm_load_si128((const __m128i *)aes_rk[0]));
    _mm_store_si128((__m128i *)dec_got, dst);
    for (int i = 0; i < 16; ++i) if (dec_got[i] != aes_pt[i]) sys_exit_group(91);

    // 2. PCLMULQDQ across all 4 quadword selector immediates (0x00, 0x01, 0x10, 0x11):
    __m128i cl_a = _mm_set_epi64x((long long)UINT64_C(0x9d7e5b3a1f2c4e81), (long long)UINT64_C(0xfedcba9876543211));
    __m128i cl_b = _mm_set_epi64x((long long)UINT64_C(0x800000000000001b), (long long)UINT64_C(0x82f63b78eb31d82e));
    __m128i cl_acc = _mm_xor_si128(_mm_clmulepi64_si128(cl_a, cl_b, 0x00), _mm_clmulepi64_si128(cl_a, cl_b, 0x01));
    cl_acc = _mm_xor_si128(cl_acc, _mm_xor_si128(_mm_clmulepi64_si128(cl_a, cl_b, 0x10), _mm_clmulepi64_si128(cl_a, cl_b, 0x11)));
    cl_acc = _mm_xor_si128(cl_acc, st);
    _Alignas(16) uint64_t cl_q[2];
    _mm_store_si128((__m128i *)cl_q, cl_acc);
    h = mix64(mix64(h, cl_q[0]), cl_q[1]);

    // 3. Hardware CRC32C across 8/16/32/64-bit operands ("123456789" -> 0xe3069283):
    uint64_t c64 = _mm_crc32_u64(0xffffffffULL, UINT64_C(0x3837363534333231));
    uint32_t c_fast = ~_mm_crc32_u8((uint32_t)c64, (uint8_t)'9');
    uint32_t c_mix  = _mm_crc32_u32(0xffffffffu, 0x34333231u);
    c_mix = _mm_crc32_u16(c_mix, 0x3635u);
    c_mix = _mm_crc32_u16(c_mix, 0x3837u);
    c_mix = ~_mm_crc32_u8(c_mix, (uint8_t)'9');
    if (c_fast != 0xe3069283u || c_mix != 0xe3069283u) sys_exit_group(92);
    h = mix64(h, c_fast);

    // 4. FMA3 128/256-bit + scalar + 132/213/231 + fmaddsub/fmsubadd + fused-rounding/subnormal/NaN-order:
    float qnan1, qnan2, qnan3, subf;
    uint32_t n1 = 0x7fc00111u, n2 = 0x7fc00222u, n3 = 0x7fc00333u, sb = 0x00400001u;
    __builtin_memcpy(&qnan1, &n1, 4);
    __builtin_memcpy(&qnan2, &n2, 4);
    __builtin_memcpy(&qnan3, &n3, 4);
    __builtin_memcpy(&subf, &sb, 4);

    __m256 fa = _mm256_set_ps(qnan1, subf, -0.0f, 0.0f, -3.25f, 1.0f + 0x1p-23f, 7.5f, -1.25f);
    __m256 fb = _mm256_set_ps(qnan2, 2.0f, +1.0f, 9.5f,  2.5f,  1.0f + 0x1p-23f, 0.0f,  4.0f);
    __m256 fc = _mm256_set_ps(qnan3, 1.0f, -0.0f, 1.25f, 0.75f, -(1.0f + 0x1p-22f), -0.0f, 5.5f);
    __m256 f_acc = _mm256_fmadd_ps(fa, fb, fc);
    f_acc = _mm256_xor_ps(f_acc, _mm256_fmsub_ps(fa, fb, fc));
    f_acc = _mm256_xor_ps(f_acc, _mm256_fnmadd_ps(fa, fb, fc));
    f_acc = _mm256_xor_ps(f_acc, _mm256_fnmsub_ps(fa, fb, fc));
    f_acc = _mm256_xor_ps(f_acc, _mm256_fmaddsub_ps(fa, fb, fc));
    f_acc = _mm256_xor_ps(f_acc, _mm256_fmsubadd_ps(fa, fb, fc));

    // Normal-only fast-path FMA3 across explicit 132 / 213 / 231 encodings:
    __m256 na = _mm256_set_ps(1.5f, -2.25f, 1.0f + 0x1p-23f, 0.0f, 8.0f, -0.5f, 3.125f, 4.0f);
    __m256 nb = _mm256_set_ps(2.0f,  4.0f,  1.0f + 0x1p-23f, 5.0f, 0.0f, -2.0f, 1.5f,  -0.25f);
    __m256 nc = _mm256_set_ps(0.5f,  9.5f, -(1.0f + 0x1p-22f), 1.0f, -0.0f, 0.25f, -4.0f, 2.0f);
    __m256 r132 = na, r213 = na, r231 = nc;
    __asm__ volatile("vfmadd132ps %2, %1, %0" : "+x"(r132) : "x"(nc), "x"(nb));
    __asm__ volatile("vfmadd213ps %2, %1, %0" : "+x"(r213) : "x"(nb), "x"(nc));
    __asm__ volatile("vfmadd231ps %2, %1, %0" : "+x"(r231) : "x"(na), "x"(nb));
    f_acc = _mm256_xor_ps(f_acc, _mm256_xor_ps(r132, _mm256_xor_ps(r213, r231)));

    __m256d da = _mm256_set_pd(1.0 + 0x1p-52, -0.0, 3.5, -2.25);
    __m256d db = _mm256_set_pd(1.0 + 0x1p-52,  5.0, 0.0,  4.0);
    __m256d dc = _mm256_set_pd(-(1.0 + 0x1p-51), -0.0, 1.5, 9.25);
    __m256d d_acc = _mm256_xor_pd(_mm256_fmadd_pd(da, db, dc), _mm256_fmsub_pd(da, db, dc));
    d_acc = _mm256_xor_pd(d_acc, _mm256_xor_pd(_mm256_fnmadd_pd(da, db, dc), _mm256_fnmsub_pd(da, db, dc)));
    d_acc = _mm256_xor_pd(d_acc, _mm256_xor_pd(_mm256_fmaddsub_pd(da, db, dc), _mm256_fmsubadd_pd(da, db, dc)));

    // Scalar FMA (preserving upper lanes untouched!):
    __m128 ssa = _mm_set_ps(11.0f, -22.0f, 33.0f, 1.0f + 0x1p-23f);
    __m128 ssb = _mm_set_ps(44.0f,  55.0f, -66.0f, 1.0f + 0x1p-23f);
    __m128 ssc = _mm_set_ps(77.0f, -88.0f, 99.0f, -(1.0f + 0x1p-22f));
    __m128 ssr = _mm_xor_ps(_mm_fmadd_ss(ssa, ssb, ssc), _mm_fmsub_ss(ssa, ssb, ssc));
    ssr = _mm_xor_ps(ssr, _mm_xor_ps(_mm_fnmadd_ss(ssa, ssb, ssc), _mm_fnmsub_ss(ssa, ssb, ssc)));
    __m128d sda = _mm_set_pd(-123.5, 1.0 + 0x1p-52);
    __m128d sdb = _mm_set_pd( 456.5, 1.0 + 0x1p-52);
    __m128d sdc = _mm_set_pd(-789.5, -(1.0 + 0x1p-51));
    __m128d sdr = _mm_xor_pd(_mm_fmadd_sd(sda, sdb, sdc), _mm_fnmsub_sd(sda, sdb, sdc));

    // 5. Media narrowing, multiply-add, high-multiply, SAD, variable shifts, and cross-lane permutes:
    __m256i p16a = _mm256_set_epi16(-32768, -129, -128, -1, 0, 127, 128, 32767,
                                    255, 256, -256, 1000, -1000, 32766, -32767, 42);
    __m256i p16b = _mm256_set_epi16(-32768, 32767, -32768, -32768, 255, -128, 300, -300,
                                    -1, 0, 1, 65535 - 65536, 12345, -23456, 77, -88);
    __m256i p32a = _mm256_set_epi32((int)0x80000000u, -32769, -32768, -1, 0, 32767, 32768, 65535);
    __m256i p32b = _mm256_set_epi32(65536, 2147483647, -65536, 100000, -100000, 1, 255, 32769);
    __m256i sh32 = _mm256_set_epi32((int)0xffffffffu, 256, 64, 32, 31, 15, 1, 0);
    __m256i sh64 = _mm256_set_epi64x((long long)UINT64_C(0xffffffff00000040), 64, 63, 0);

    __m256i m_acc = _mm256_packs_epi16(p16a, p16b);
    m_acc = _mm256_xor_si256(m_acc, _mm256_packus_epi16(p16a, p16b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_packs_epi32(p32a, p32b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_packus_epi32(p32a, p32b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_madd_epi16(p16a, p16b));     // includes -32768*-32768*2 wraparound!
    m_acc = _mm256_xor_si256(m_acc, _mm256_maddubs_epi16(p16a, p16b));  // includes 255*-128*2 -> -32768 sat!
    m_acc = _mm256_xor_si256(m_acc, _mm256_mulhi_epi16(p16a, p16b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_mulhi_epu16(p16a, p16b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_sad_epu8(p16a, p16b));
    m_acc = _mm256_xor_si256(m_acc, _mm256_sllv_epi32(p32a, sh32));
    m_acc = _mm256_xor_si256(m_acc, _mm256_srlv_epi32(p32a, sh32));
    m_acc = _mm256_xor_si256(m_acc, _mm256_srav_epi32(p32a, sh32));
    m_acc = _mm256_xor_si256(m_acc, _mm256_sllv_epi64(p32a, sh64));
    m_acc = _mm256_xor_si256(m_acc, _mm256_srlv_epi64(p32a, sh64));

    __m256i pvar_idx = _mm256_set_epi32(0, 7, 2, 5, 6, 1, 4, 3);
    __m256i pvar_pd  = _mm256_set_epi64x(0, 2, 2, 0); // bit 1 selects lane in each 128-bit half
    m_acc = _mm256_xor_si256(m_acc, _mm256_permutevar8x32_epi32(p32a, pvar_idx));
    m_acc = _mm256_xor_si256(m_acc, _mm256_castps_si256(_mm256_permutevar8x32_ps(na, pvar_idx)));
    m_acc = _mm256_xor_si256(m_acc, _mm256_castps_si256(_mm256_permutevar_ps(na, pvar_idx)));
    m_acc = _mm256_xor_si256(m_acc, _mm256_castpd_si256(_mm256_permutevar_pd(da, pvar_pd)));

    // 128-bit SSE4.1 packusdw + AVX permutevar_ps/pd + page-straddling unaligned 256-bit store/load (offset 4083):
    __m128i sse_pk = _mm_packus_epi32(_mm256_castsi256_si128(p32a), _mm256_castsi256_si128(p32b));
    __m128  sse_pv = _mm_permutevar_ps(_mm256_castps256_ps128(na), _mm256_castsi256_si128(pvar_idx));
    __m128d sse_pd = _mm_permutevar_pd(_mm256_castpd256_pd128(da), _mm256_castsi256_si128(pvar_pd));

    // 6. 16-YMM (32 live IR_V128 SSA values) high register-pressure chain + page-straddling unaligned 256-bit store/load:
    __m256i y0 = p16a, y1 = p16b, y2 = p32a, y3 = p32b;
    __m256i y4 = _mm256_add_epi16(y0, y1), y5 = _mm256_sub_epi32(y2, y3);
    __m256i y6 = _mm256_madd_epi16(y0, y4), y7 = _mm256_sad_epu8(y1, y5);
    __m256i y8 = _mm256_packs_epi16(y4, y6), y9 = _mm256_packus_epi32(y5, y7);
    __m256i y10 = _mm256_sllv_epi32(y2, sh32), y11 = _mm256_srav_epi32(y3, sh32);
    __m256i y12 = _mm256_mulhi_epi16(y8, y9), y13 = _mm256_mulhi_epu16(y10, y11);
    __m256i y14 = _mm256_maddubs_epi16(y12, y13), y15 = _mm256_xor_si256(y14, m_acc);
    __m256i yfold = _mm256_xor_si256(_mm256_xor_si256(_mm256_xor_si256(y0, y1), _mm256_xor_si256(y2, y3)),
                    _mm256_xor_si256(_mm256_xor_si256(_mm256_xor_si256(y4, y5), _mm256_xor_si256(y6, y7)),
                    _mm256_xor_si256(_mm256_xor_si256(_mm256_xor_si256(y8, y9), _mm256_xor_si256(y10, y11)),
                                     _mm256_xor_si256(_mm256_xor_si256(y12, y13), _mm256_xor_si256(y14, y15)))));

    __m256i combined = _mm256_xor_si256(yfold, _mm256_xor_si256(_mm256_castps_si256(f_acc), _mm256_castpd_si256(d_acc)));
    _mm256_storeu_si256((__m256i *)(g_cross_page_buf + 4083), combined);
    __m256i reloaded = _mm256_loadu_si256((const __m256i *)(g_cross_page_buf + 4083));

    _Alignas(32) uint64_t out256[4];
    _Alignas(16) uint64_t out128[2];
    _mm256_store_si256((__m256i *)out256, reloaded);
    for (int k = 0; k < 4; ++k) h = mix64(h, out256[k]);
    _mm_store_si128((__m128i *)out128, _mm_xor_si128(sse_pk, _mm_xor_si128(_mm_castps_si128(ssr),
                    _mm_xor_si128(_mm_castpd_si128(sdr), _mm_xor_si128(_mm_castps_si128(sse_pv), _mm_castpd_si128(sse_pd))))));
    h = mix64(mix64(h, out128[0]), out128[1]);
    return h;
}
#endif

static uint32_t crc32_buf(const uint8_t *p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1u));
    }
    return ~crc;
}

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

__attribute__((noinline)) static uint64_t test_unaligned_and_sext(void) {
    uint8_t raw[32];
    for (int i = 0; i < 32; ++i) raw[i] = (uint8_t)(i * 37 + 0x85);
    uint64_t h = 0x123456789abcdef0ULL;
    for (int off = 0; off < 16; ++off) {
        uint16_t u16; uint32_t u32; uint64_t u64;
        int8_t s8 = (int8_t)raw[off];
        __builtin_memcpy(&u16, raw + off, 2);
        __builtin_memcpy(&u32, raw + off + 1, 4);
        __builtin_memcpy(&u64, raw + off + 3, 8);
        h = mix64(h, (uint64_t)(int64_t)s8);
        h = mix64(h, (uint64_t)(int64_t)(int16_t)u16);
        h = mix64(h, (uint64_t)(int64_t)(int32_t)u32);
        h = mix64(h, u64);
    }
    return h;
}

__attribute__((noinline)) static uint64_t test_ieee754(void) {
    volatile double a = 3.141592653589793;
    volatile double b = -2.718281828459045;
    volatile float fa = 1.5f;
    volatile float fb = -0.25f;
    uint64_t h = 0;
    for (int i = 0; i < 16; ++i) {
        double c = (a * b) + (double)i / 3.0;
        float fc = (fa - fb) * (float)(i + 1) / 7.0f;
        uint64_t db = 0; uint32_t fb_bits = 0;
        __builtin_memcpy(&db, &c, 8);
        __builtin_memcpy(&fb_bits, &fc, 4);
        h = mix64(h, db);
        h = mix64(h, (uint64_t)fb_bits);
        h = mix64(h, (uint64_t)(int64_t)c);
        h = mix64(h, (uint64_t)(int32_t)fc);
        h = mix64(h, (c < a) ? 1u : 2u);
        h = mix64(h, (fc == fa) ? 3u : 4u);
        a = c * 0.5 + 1.0;
        fa = fc * 0.5f - 0.125f;
    }
    // NaN / -0.0 / Inf comparisons
    volatile double zero = 0.0;
    volatile double nanv = zero / zero;
    volatile double nzero = -0.0;
    h = mix64(h, (nanv == nanv) ? 11u : 22u);
    h = mix64(h, (nanv < 1.0) ? 33u : 44u);
    h = mix64(h, (nzero == zero) ? 55u : 66u);
    return h;
}

__attribute__((noinline)) static uint64_t test_atomics_and_div0(void) {
    _Atomic uint8_t a8 = 0x5au;
    _Atomic uint16_t a16 = 0x1234u;
    _Atomic uint32_t a32 = 0xdeadbeefu;
    _Atomic uint64_t a64 = UINT64_C(0x0123456789abcdef);
    uint64_t h = 1;
    h = mix64(h, atomic_fetch_add(&a8, 0x33u));
    h = mix64(h, atomic_fetch_xor(&a8, 0xffu));
    uint16_t e16 = 0x1234u;
    h = mix64(h, atomic_compare_exchange_strong(&a16, &e16, 0x5678u));
    h = mix64(h, atomic_compare_exchange_strong(&a16, &e16, 0x9999u));
    h = mix64(h, e16);
    h = mix64(h, atomic_fetch_sub(&a32, 0x11111111u));
    h = mix64(h, atomic_exchange(&a32, 0xcafebabeu));
    uint64_t e64 = UINT64_C(0x0123456789abcdef);
    h = mix64(h, atomic_compare_exchange_strong(&a64, &e64, UINT64_C(0xfedcba9876543210)));
    h = mix64(h, atomic_fetch_or(&a64, UINT64_C(0x00ff00ff00ff00ff)));
    h = mix64(h, atomic_fetch_and(&a64, UINT64_C(0xfff0fff0fff0fff0)));
    h = mix64(h, atomic_load(&a64));
#if defined(__aarch64__)
    uint64_t r1, r2, r3;
    uint64_t num = UINT64_C(0x8000000000000000), neg1 = UINT64_C(0xffffffffffffffff), zero = 0;
    __asm__ volatile("sdiv %0, %1, %2" : "=r"(r1) : "r"(num), "r"(neg1));
    __asm__ volatile("sdiv %0, %1, %2" : "=r"(r2) : "r"(num), "r"(zero));
    __asm__ volatile("udiv %0, %1, %2" : "=r"(r3) : "r"(num), "r"(zero));
    h = mix64(h, r1); h = mix64(h, r2); h = mix64(h, r3);
#endif
    return h;
}

static void put_hex64(char *dst, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        dst[i] = hex[v & 0xfu];
        v >>= 4;
    }
}

void _start(void) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
#if defined(__x86_64__)
    hash = mix64(hash, test_fma_cancellation_underflow());
#endif

    // 1. Dense switch jump-table + 128-bit mulh + signed/unsigned div + clz/ctz/bswap
    uint64_t v = UINT64_C(0xfedcba9876543211);
    for (uint32_t i = 0; i < 64; ++i) {
        v = dense_switch(i, v);
        hash = mix64(hash, v);
    }

    // 2. Indirect function pointer dispatch table
    BinFn fns[4] = {fn_add, fn_xor, fn_mul, fn_rot};
    for (uint32_t i = 0; i < 32; ++i) {
        v = fns[i & 3u](v, (uint64_t)i * 17u + 3u);
        hash = mix64(hash, v);
    }

    // 3. Recursion + RAS + AVX2/FMA3/AES/PCLMUL/CRC32/NEON SIMD + unaligned loads/stores + sign extensions + IEEE-754 FP + atomics/div0
    hash = mix64(hash, test_simd_and_ras_torture());
#if defined(__x86_64__)
    hash = mix64(hash, test_fma_crypto_media_torture());
#endif
    hash = mix64(hash, test_unaligned_and_sext());
    hash = mix64(hash, test_ieee754());
    hash = mix64(hash, test_atomics_and_div0());

    // 4. QuickSort + CRC32 + 8x8 MatMul
    uint32_t arr[128];
    uint32_t s = 0x13579bdfu;
    for (int i = 0; i < 128; ++i) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        arr[i] = s;
    }
    qsort_u32(arr, 0, 127);
    for (int r = 0; r < 12; ++r) {
        uint32_t c = crc32_buf((const uint8_t *)arr, sizeof(arr));
        hash = mix64(hash, c);
        arr[r & 127] ^= c;
    }

    int32_t a[64], b[64], c[64];
    for (int i = 0; i < 64; ++i) {
        a[i] = (int32_t)(arr[i] & 0xff) - 128;
        b[i] = (int32_t)(arr[i + 64] & 0xff) - 128;
    }
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            int32_t sum = 0;
            for (int k = 0; k < 8; ++k) sum += a[i * 8 + k] * b[k * 8 + j];
            c[i * 8 + j] = sum;
        }
    }
    for (int i = 0; i < 64; ++i) hash = mix64(hash, (uint64_t)(uint32_t)c[i]);

    char msg[26] = "HASH=0000000000000000\n";
    put_hex64(msg + 5, hash);
    sys_write(1, msg, 22);
    sys_exit_group(42);
}
EOF

"$zig" cc -target aarch64-linux-musl -O0 -fno-sanitize=undefined -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_aarch64_O0.elf"
"$zig" cc -target aarch64-linux-musl -O2 -fno-sanitize=undefined -fno-vectorize -fno-slp-vectorize -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_aarch64_O2.elf"
"$zig" cc -target x86_64-linux-musl -O0 -mavx2 -mfma -maes -mpclmul -msse4.2 -fno-sanitize=undefined -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_x86_64_O0.elf"
"$zig" cc -target x86_64-linux-musl -O2 -mavx2 -mfma -maes -mpclmul -msse4.2 -fno-sanitize=undefined -fno-vectorize -fno-slp-vectorize -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_x86_64_O2.elf"

# ---- 2. Cross-arch ELF IR JIT + Lockstep Differential + SMC + Fault runner ----
cat >"$out/runner.c" <<'EOF'
#include "arch/ir/ir.h"
#include "arch/ir/ir_cache.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_jit.h"

#if defined(IRJIT_GUEST_AARCH64)
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#elif defined(IRJIT_GUEST_X86_64)
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
#endif

#if defined(__aarch64__) || defined(__arm64__)
#include "arch/ir/emit_aarch64.h"
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#elif defined(__x86_64__)
#include "arch/ir/emit_x86_64.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf64Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64Phdr;

enum { GUEST_ARENA_SIZE = 16u * 1024u * 1024u };

typedef struct {
    uint8_t *mem;
    size_t size;
    uint64_t entry;
    char out_buf[1024];
    size_t out_len;
    int exited;
    int exit_code;
} GuestImage;

static int load_elf(const char *path, GuestImage *img) {
    memset(img, 0, sizeof(*img));
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= (long)sizeof(Elf64Ehdr)) { fclose(f); return -1; }
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, f) != (size_t)fsz) { free(raw); fclose(f); return -1; }
    fclose(f);

    Elf64Ehdr eh;
    memcpy(&eh, raw, sizeof(eh));
    if (eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
        free(raw);
        return -1;
    }

    img->mem = (uint8_t *)calloc(1, GUEST_ARENA_SIZE);
    if (!img->mem) { free(raw); return -1; }
    img->size = GUEST_ARENA_SIZE;
    uint64_t base = (eh.e_type == 3) ? 0x100000u : 0u;
    img->entry = base + eh.e_entry;

    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph;
        memcpy(&ph, raw + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof(ph));
        if (ph.p_type != 1) continue;
        uint64_t dst = base + ph.p_vaddr;
        if (dst + ph.p_memsz > img->size || ph.p_offset + ph.p_filesz > (uint64_t)fsz) {
            free(img->mem);
            free(raw);
            return -1;
        }
        if (ph.p_filesz > 0) memcpy(img->mem + dst, raw + ph.p_offset, (size_t)ph.p_filesz);
    }
    free(raw);
    return 0;
}

static int mem_read(void *ctx, uint64_t addr, void *out, size_t size) {
    GuestImage *img = (GuestImage *)ctx;
    if (addr > img->size || size > img->size - addr) return IR_FAULT_MAPERR;
    memcpy(out, img->mem + addr, size);
    return 0;
}

static int mem_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    GuestImage *img = (GuestImage *)ctx;
    if (addr > img->size || size > img->size - addr) return IR_FAULT_MAPERR;
    memcpy(img->mem + addr, in, size);
    return 0;
}

static size_t guest_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    GuestImage *img = (GuestImage *)ctx;
    if (pc >= img->size) return 0;
    size_t avail = img->size - (size_t)pc;
    if (max > avail) max = avail;
    memcpy(out, img->mem + pc, max);
    return max;
}

static int always_writable(void *ctx, uint64_t pc, size_t len) {
    (void)ctx; (void)pc; (void)len;
    return 1;
}

// A block of the image for a test itself, by the lift the block cache is given.
static int lift_image(int (*lift)(IrCodeCopy *, IrBlock *, uint64_t), GuestImage *img, IrBlock *b, uint64_t pc) {
    IrCodeCopy code;
    ir_code_copy_start(&code, img, guest_read_code, NULL);
    return lift(&code, b, pc);
}

static int guest_lift(IrCodeCopy *code, IrBlock *b, uint64_t pc) {
#if defined(IRJIT_GUEST_AARCH64)
    AArch64LiftSource src = {.ctx = code, .fetch = ir_code_fetch};
    AArch64LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .stop_at_call = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
#elif defined(IRJIT_GUEST_X86_64)
    X86LiftSource src = {.ctx = code, .fetch = ir_code_fetch};
    X86LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .inline_float = 1, .stop_at_call = 1};
    return x86_lift_block(b, pc, &src, &opt);
#endif
}

static int host_ir_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
#if defined(__aarch64__) || defined(__arm64__)
    return ir_a64_emit_jit(block, out, cap_bytes, out_bytes);
#elif defined(__x86_64__)
    return ir_x64_emit_jit(block, out, cap_bytes, out_bytes);
#endif
}

static int host_ir_emit_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                              IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs) {
#if defined(__aarch64__) || defined(__arm64__)
    return ir_a64_emit_jit_reloc(block, out, cap_bytes, out_bytes, relocs, max_relocs, out_nrelocs);
#elif defined(__x86_64__)
    return ir_x64_emit_jit_reloc(block, out, cap_bytes, out_bytes, relocs, max_relocs, out_nrelocs);
#endif
}

static void host_begin_write(void *ptr, size_t len, void *ctx) {
    (void)ptr; (void)len; (void)ctx;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(0);
#endif
}

static void host_end_write(void *ptr, size_t used, void *ctx) {
    (void)ctx;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(1);
    if (used > 0) sys_icache_invalidate(ptr, used);
#elif defined(__aarch64__)
    if (used > 0) __builtin___clear_cache((char *)ptr, (char *)ptr + used);
#else
    (void)ptr; (void)used;
#endif
}

static uint8_t *alloc_exec(size_t bytes) {
    int mflags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    mflags |= MAP_JIT;
#endif
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, mflags, -1, 0);
    return p == MAP_FAILED ? NULL : (uint8_t *)p;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int handle_syscall(GuestImage *img, void *state_ptr) {
#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState *s = (AArch64CpuState *)state_ptr;
    uint64_t nr = s->x[8], a0 = s->x[0], a1 = s->x[1], a2 = s->x[2];
    if (nr == 64 && a0 == 1) {
        size_t n = (size_t)a2;
        if (a1 + n <= img->size && img->out_len + n < sizeof(img->out_buf)) {
            memcpy(img->out_buf + img->out_len, img->mem + a1, n);
            img->out_len += n;
            img->out_buf[img->out_len] = '\0';
        }
        s->x[0] = a2;
        return 0;
    }
    if (nr == 94 || nr == 93) {
        img->exited = 1;
        img->exit_code = (int)(a0 & 0xffu);
        return 1;
    }
    s->x[0] = (uint64_t)-38LL;
    return 0;
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState *s = (X86CpuState *)state_ptr;
    uint64_t nr = s->gpr[X86_RAX], a0 = s->gpr[X86_RDI], a1 = s->gpr[X86_RSI], a2 = s->gpr[X86_RDX];
    if (nr == 1 && a0 == 1) {
        size_t n = (size_t)a2;
        if (a1 + n <= img->size && img->out_len + n < sizeof(img->out_buf)) {
            memcpy(img->out_buf + img->out_len, img->mem + a1, n);
            img->out_len += n;
            img->out_buf[img->out_len] = '\0';
        }
        s->gpr[X86_RAX] = a2;
        return 0;
    }
    if (nr == 231 || nr == 60) {
        img->exited = 1;
        img->exit_code = (int)(a0 & 0xffu);
        return 1;
    }
    s->gpr[X86_RAX] = (uint64_t)-38LL;
    return 0;
#endif
}

// Compare full architectural state (excluding transient IR scratch spans)
static int states_equal(const void *a_ptr, const void *b_ptr, uint64_t step, uint64_t pc) {
#if defined(IRJIT_GUEST_AARCH64)
    const AArch64CpuState *a = (const AArch64CpuState *)a_ptr;
    const AArch64CpuState *b = (const AArch64CpuState *)b_ptr;
    for (int i = 0; i < 31; ++i) {
        if (a->x[i] != b->x[i]) {
            fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: X%d interp=0x%llx jit=0x%llx\n",
                    (unsigned long long)step, (unsigned long long)pc, i,
                    (unsigned long long)a->x[i], (unsigned long long)b->x[i]);
            return 0;
        }
    }
    if (a->sp != b->sp || a->pc != b->pc || a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v) {
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: SP/PC/NZCV interp=(0x%llx,0x%llx,%u%u%u%u) jit=(0x%llx,0x%llx,%u%u%u%u)\n",
                (unsigned long long)step, (unsigned long long)pc,
                (unsigned long long)a->sp, (unsigned long long)a->pc, a->n, a->z, a->c, a->v,
                (unsigned long long)b->sp, (unsigned long long)b->pc, b->n, b->z, b->c, b->v);
        return 0;
    }
    if (memcmp(a->vreg, b->vreg, sizeof(a->vreg)) != 0) {
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: VREG mismatch\n",
                (unsigned long long)step, (unsigned long long)pc);
        return 0;
    }
    return 1;
#elif defined(IRJIT_GUEST_X86_64)
    const X86CpuState *a = (const X86CpuState *)a_ptr;
    const X86CpuState *b = (const X86CpuState *)b_ptr;
    for (int i = 0; i < 16; ++i) {
        if (a->gpr[i] != b->gpr[i]) {
            fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: GPR[%d] interp=0x%llx jit=0x%llx\n",
                    (unsigned long long)step, (unsigned long long)pc, i,
                    (unsigned long long)a->gpr[i], (unsigned long long)b->gpr[i]);
            return 0;
        }
    }
    if (a->rip != b->rip || x86_cpu_state_rflags(a) != x86_cpu_state_rflags(b) ||
        a->rflags_rest != b->rflags_rest) {
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: RIP/FLAGS mismatch\n",
                (unsigned long long)step, (unsigned long long)pc);
        return 0;
    }
    if (memcmp(a->fx + 160, b->fx + 160, 256) != 0) { // XMM0..XMM15
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: XMM mismatch\n",
                (unsigned long long)step, (unsigned long long)pc);
        return 0;
    }
    if (memcmp(a->ymmh, b->ymmh, sizeof(a->ymmh)) != 0) { // YMM0..YMM15 upper 128-bit halves
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: YMMH mismatch\n",
                (unsigned long long)step, (unsigned long long)pc);
        return 0;
    }
    if (memcmp(a->fx + 24, b->fx + 24, 4) != 0) { // MXCSR
        fprintf(stderr, "LOCKSTEP DIVERGENCE at step=%llu pc=0x%llx: MXCSR mismatch\n",
                (unsigned long long)step, (unsigned long long)pc);
        return 0;
    }
    return 1;
#endif
}

static int run_lockstep(const char *elf_path, uint64_t *out_blocks, char *out_msg, IrJitStats *out_stats) {
    GuestImage ref_img, jit_img;
    if (load_elf(elf_path, &ref_img) != 0) return -1;
    if (load_elf(elf_path, &jit_img) != 0) { free(ref_img.mem); return -1; }

#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState ref_st, jit_st;
    aarch64_cpu_state_init(&ref_st, NULL);
    ref_st.pc = ref_img.entry; ref_st.sp = GUEST_ARENA_SIZE - 4096u;
    jit_st = ref_st;
    const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState ref_st, jit_st;
    x86_cpu_state_init(&ref_st, NULL);
    ref_st.rip = ref_img.entry; ref_st.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
    jit_st = ref_st;
    const IrGuest *guest = &x86_ir_guest;
#endif

    _Atomic uint64_t gen = 1;
    IrMemory ref_mem = {.ctx = &ref_img, .delta = (uintptr_t)ref_img.mem, .limit = ref_img.size, .read = mem_read, .write = mem_write};
    IrMemory jit_mem = {.ctx = &jit_img, .delta = (uintptr_t)jit_img.mem, .limit = jit_img.size, .read = mem_read, .write = mem_write};
    IrCacheHost ref_host = {.ctx = &ref_img, .guest = guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen, .owner = 1};
    IrCacheHost jit_host = {.ctx = &jit_img, .guest = guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen, .owner = 2};

    IrCache cache; IrInterp interp;
    if (ir_cache_init(&cache, 10, 0) != 0) { free(ref_img.mem); free(jit_img.mem); return -2; }
    ir_interp_init(&interp);

    size_t arena_sz = 2u * 1024u * 1024u;
    uint8_t *arena = alloc_exec(arena_sz);
    IrJit jit;
    IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
    if (!arena || ir_jit_init(&jit, host_ir_emit, arena, arena_sz, &eops, 10) != 0) {
        if (arena) munmap(arena, arena_sz);
        ir_interp_destroy(&interp); ir_cache_destroy(&cache);
        free(ref_img.mem); free(jit_img.mem);
        return -3;
    }
    ir_jit_enable_fast(&jit, NULL, NULL);

    int rc = 0;
    uint64_t steps = 0;
    while (!ref_img.exited && !jit_img.exited) {
        uint64_t pc = 0;
        memcpy(&pc, (const uint8_t *)&ref_st + guest->pc_offset, sizeof(pc));
        const IrInterpCode *code = ir_cache_block(&cache, &ref_host, pc);
        if (!code) { rc = -4; break; }
        IrExit rex = {0}, jex = {0};
        if (ir_interp_exec(&interp, code, &ref_st, &ref_mem, &rex) != 0) { rc = -5; break; }
        if (ir_jit_step(&jit, &jit_host, &jit_st, &jit_mem, &jex) != 0) { rc = -6; break; }

        if (rex.kind != jex.kind || rex.trap != jex.trap || rex.fault != jex.fault ||
            rex.write != jex.write || rex.pc != jex.pc || rex.info != jex.info) {
            fprintf(stderr, "LOCKSTEP EXIT DIVERGENCE at step=%llu pc=0x%llx: interp(k=%u,t=%u,f=%u,pc=0x%llx) jit(k=%u,t=%u,f=%u,pc=0x%llx)\n",
                    (unsigned long long)steps, (unsigned long long)pc,
                    rex.kind, rex.trap, rex.fault, (unsigned long long)rex.pc,
                    jex.kind, jex.trap, jex.fault, (unsigned long long)jex.pc);
            rc = -7;
            break;
        }
        if (!states_equal(&ref_st, &jit_st, steps, pc)) { rc = -8; break; }
        steps++;

        if (rex.kind == IR_EXIT_SYSCALL) {
            int rdone = handle_syscall(&ref_img, &ref_st);
            int jdone = handle_syscall(&jit_img, &jit_st);
            if (rdone != jdone) { rc = -9; break; }
            if (rdone) break;
        } else if (rex.kind != IR_EXIT_JUMP) {
            fprintf(stderr, "unexpected lockstep exit kind=%u trap=%u fault=%u pc=0x%llx\n",
                    rex.kind, rex.trap, rex.fault, (unsigned long long)rex.pc);
            rc = -10;
            break;
        }
    }

    if (rc == 0 && (ref_img.exit_code != 42 || jit_img.exit_code != 42 || strcmp(ref_img.out_buf, jit_img.out_buf) != 0)) {
        rc = -11;
    }
    if (out_blocks) *out_blocks = steps;
    if (out_msg) strcpy(out_msg, jit_img.out_buf);
    if (out_stats) *out_stats = jit.stats;

    ir_jit_destroy(&jit);
    munmap(arena, arena_sz);
    ir_interp_destroy(&interp);
    ir_cache_destroy(&cache);
    free(ref_img.mem);
    free(jit_img.mem);
    return rc;
}

// Test Self-Modifying Code (SMC) invalidation + exact IR_EXIT_FAULT parity
static int test_smc_and_fault(void) {
    GuestImage img = {0};
    size_t img_size = (size_t)1u << (IR_JIT_CHAIN_BITS + 3);
    if (img_size < 65536u) img_size = 65536u;
    img.mem = (uint8_t *)calloc(1, img_size);
    img.size = img_size;
    uint64_t code_pc = 0x1000;
    uint64_t fault_pc = 0x2000;

#if defined(IRJIT_GUEST_AARCH64)
    // Code at 0x1000: movz x0, #0x1111; svc #0
    uint32_t insn_v1[2] = {0xd2822220u, 0xd4000001u};
    // Code at 0x1000 after SMC: movz x0, #0x2222; svc #0
    uint32_t insn_v2[2] = {0xd2844440u, 0xd4000001u};
    // Fault code at 0x2000: ldr x0, [x1]
    uint32_t insn_flt[1] = {0xf9400020u};
    memcpy(img.mem + code_pc, insn_v1, sizeof(insn_v1));
    memcpy(img.mem + fault_pc, insn_flt, sizeof(insn_flt));
    const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
    // Code at 0x1000: mov eax, 0x1111; syscall
    uint8_t insn_v1[7] = {0xb8, 0x11, 0x11, 0x00, 0x00, 0x0f, 0x05};
    // Code at 0x1000 after SMC: mov eax, 0x2222; syscall
    uint8_t insn_v2[7] = {0xb8, 0x22, 0x22, 0x00, 0x00, 0x0f, 0x05};
    // Fault code at 0x2000: mov rax, [rdi]
    uint8_t insn_flt[3] = {0x48, 0x8b, 0x07};
    memcpy(img.mem + code_pc, insn_v1, sizeof(insn_v1));
    memcpy(img.mem + fault_pc, insn_flt, sizeof(insn_flt));
    const IrGuest *guest = &x86_ir_guest;
#endif

    _Atomic uint64_t gen = 1;
    IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = mem_read, .write = mem_write};
    IrCacheHost host = {
        .ctx = &img, .guest = guest, .read_code = guest_read_code, .lift = guest_lift,
        .generation = &gen, .writable = always_writable, .owner = 1,
    };
    uint8_t *arena = alloc_exec(65536);
    IrJit jit;
    IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
    if (!arena || ir_jit_init(&jit, host_ir_emit, arena, 65536, &eops, 6) != 0) { free(img.mem); return -1; }
    ir_jit_enable_fast(&jit, NULL, NULL);

    int rc = 0;
#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState st;
    aarch64_cpu_state_init(&st, NULL);
    st.pc = code_pc;
    IrExit ex = {0};
    if (ir_jit_step(&jit, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL || st.x[0] != 0x1111u) rc = -2;
    // Now overwrite guest code in-place (SMC) WITHOUT bumping gen!
    memcpy(img.mem + code_pc, insn_v2, sizeof(insn_v2));
    st.pc = code_pc; st.x[0] = 0;
    if (rc == 0 && (ir_jit_step(&jit, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL || st.x[0] != 0x2222u ||
                    jit.stats.smc_invalidations == 0)) rc = -3;
    // Exact IR_EXIT_FAULT parity vs ir_interp
    AArch64CpuState rst, jst;
    aarch64_cpu_state_init(&rst, NULL);
    rst.pc = fault_pc; rst.x[1] = 0x70000000ULL;
    jst = rst;
    IrExit rex = {0}, jex = {0};
    IrBlock fb; ir_block_init(&fb, guest); lift_image(guest_lift, &img, &fb, fault_pc);
    IrInterp inp; ir_interp_init(&inp);
    ir_interp_run(&inp, &fb, &rst, &mem, &rex);
    ir_jit_step(&jit, &host, &jst, &mem, &jex);
    if (rc == 0 && (jex.kind != IR_EXIT_FAULT || jex.fault != rex.fault || jex.write != rex.write ||
                    jex.info != 0x70000000ULL || jex.pc != rex.pc)) rc = -4;
    ir_interp_destroy(&inp); ir_block_destroy(&fb);
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState st;
    x86_cpu_state_init(&st, NULL);
    st.rip = code_pc;
    IrExit ex = {0};
    if (ir_jit_step(&jit, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL || st.gpr[X86_RAX] != 0x1111u) rc = -2;
    memcpy(img.mem + code_pc, insn_v2, sizeof(insn_v2));
    st.rip = code_pc; st.gpr[X86_RAX] = 0;
    if (rc == 0 && (ir_jit_step(&jit, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL ||
                    st.gpr[X86_RAX] != 0x2222u || jit.stats.smc_invalidations == 0)) rc = -3;
    X86CpuState rst, jst;
    x86_cpu_state_init(&rst, NULL);
    rst.rip = fault_pc; rst.gpr[X86_RDI] = 0x70000000ULL;
    jst = rst;
    IrExit rex = {0}, jex = {0};
    IrBlock fb; ir_block_init(&fb, guest); lift_image(guest_lift, &img, &fb, fault_pc);
    IrInterp inp; ir_interp_init(&inp);
    ir_interp_run(&inp, &fb, &rst, &mem, &rex);
    ir_jit_step(&jit, &host, &jst, &mem, &jex);
    if (rc == 0 && (jex.kind != IR_EXIT_FAULT || jex.fault != rex.fault || jex.write != rex.write ||
                    jex.info != 0x70000000ULL || jex.pc != rex.pc)) rc = -4;
    ir_interp_destroy(&inp); ir_block_destroy(&fb);
#endif

    // Audit regressions:
    //  a) wraparound address (UINT64_MAX - 2, size=8) & straddling limit (limit - 4, size=8) must fault
    //  b) IR_V128 IR_EQ/IR_NE differing only in upper 64 bits + 64-bit cond=0x100000000ULL in IR_SELECT/IR_EXIT_IF
    if (rc == 0) {
        uint64_t bad_addrs[2] = {UINT64_MAX - 2u, img.size - 4u};
        for (int k = 0; k < 2 && rc == 0; ++k) {
            IrExit jex = {0};
#if defined(IRJIT_GUEST_AARCH64)
            AArch64CpuState jst; aarch64_cpu_state_init(&jst, NULL);
            jst.pc = fault_pc; jst.x[1] = bad_addrs[k];
#elif defined(IRJIT_GUEST_X86_64)
            X86CpuState jst; x86_cpu_state_init(&jst, NULL);
            jst.rip = fault_pc; jst.gpr[X86_RDI] = bad_addrs[k];
#endif
            if (ir_jit_step(&jit, &host, &jst, &mem, &jex) != 0 || jex.kind != IR_EXIT_FAULT || jex.info != bad_addrs[k]) {
                rc = -7 - k;
            }
        }
    }
    if (rc == 0) {
        // Direct IR block test: V128 EQ/NE upper-64-bit diff + 64-bit cond 0x100000000ULL in SELECT & EXIT_IF
        IrBlock b;
        ir_block_init(&b, guest);
        ir_block_reset(&b, 0x3000);
        ir_begin_insn(&b, 0x3000);
        IrValue c_hi = ir_const(&b, IR_I64, UINT64_C(0x100000000));
        IrValue v_yes = ir_const(&b, IR_I64, 0xaaaa);
        IrValue v_no = ir_const(&b, IR_I64, 0xbbbb);
        IrValue sel = ir_select(&b, c_hi, v_yes, v_no);
        // V128 EQ/NE on two vectors differing only in upper 64 bits (stored in guest state scratch)
        uint32_t voff0 = guest->scratch_offset;
        uint32_t voff1 = guest->scratch_offset + 16u;
        IrValue va = ir_get(&b, IR_V128, voff0);
        IrValue vb = ir_get(&b, IR_V128, voff1);
        IrValue veq = ir_cmp(&b, IR_EQ, va, vb);
        IrValue vne = ir_cmp(&b, IR_NE, va, vb);
        ir_put(&b, voff0 + 32u, sel);
        ir_put(&b, voff0 + 40u, ir_conv(&b, IR_ZEXT, IR_I64, veq));
        ir_put(&b, voff0 + 48u, ir_conv(&b, IR_ZEXT, IR_I64, vne));
        ir_exit_if(&b, c_hi, IR_TRAP_NONE, 0x4444u);
        ir_term_jump(&b, 0x5555u);

        size_t emitted = 0;
        host_begin_write(arena, 65536, NULL);
        int erc = host_ir_emit(&b, arena, 65536, &emitted);
        host_end_write(arena, erc == 0 ? emitted : 0, NULL);
        if (erc != 0) {
            rc = -9;
        } else {
            uint8_t *rst = (uint8_t *)calloc(1, guest->state_size);
            uint8_t *jst = (uint8_t *)calloc(1, guest->state_size);
            uint64_t v0[2] = {0x1111, 0xaaaa};
            uint64_t v1[2] = {0x1111, 0xbbbb};
            memcpy(rst + voff0, v0, 16); memcpy(rst + voff1, v1, 16);
            memcpy(jst, rst, guest->state_size);
            IrExit rex = {0}, jex = {0};
            IrInterp inp; ir_interp_init(&inp);
            ir_interp_run(&inp, &b, rst, &mem, &rex);
            uint64_t *vals = (uint64_t *)calloc((size_t)(b.nops ? b.nops : 1) * 2u, sizeof(uint64_t));
            IrJitFastCtx *dctx = (IrJitFastCtx *)calloc(1, sizeof(*dctx));
            ir_jit_tlb_flush(dctx);
            ir_jit_chain_flush(dctx);
            dctx->exit = &jex;
            dctx->values = vals;
            ((IrJitBlockFn)(uintptr_t)arena)(jst, &mem, &jex, vals, dctx);
            free(dctx);
            uint64_t jsel = 0, jeq = 9, jne = 9;
            memcpy(&jsel, jst + voff0 + 32u, 8);
            memcpy(&jeq, jst + voff0 + 40u, 8);
            memcpy(&jne, jst + voff0 + 48u, 8);
            if (jex.kind != IR_EXIT_JUMP || jex.pc != 0x4444u || rex.pc != 0x4444u ||
                jsel != 0xaaaau || jeq != 0u || jne != 1u ||
                memcmp(rst + voff0 + 32u, jst + voff0 + 32u, 24) != 0) {
                fprintf(stderr, "DIRECT IR REGRESSION FAILED: pc=0x%llx sel=0x%llx eq=%llu ne=%llu\n",
                        (unsigned long long)jex.pc, (unsigned long long)jsel,
                        (unsigned long long)jeq, (unsigned long long)jne);
                rc = -10;
            }
            free(vals); ir_interp_destroy(&inp); free(rst); free(jst);
        }
        ir_block_destroy(&b);
    }
    // c) Adversarial IR_OP_COLD mid-block fault state + flag recovery vs hot fallthrough
    if (rc == 0) {
        uint64_t cold_pc = 0x3800u;
#if defined(IRJIT_GUEST_AARCH64)
        // insn0: adds x0, x0, x2 (sets x0 + NZCV, ALL marked IR_OP_COLD because insn2 kills x0 & NZCV!)
        // insn1: ldr x4, [x1]    (faults when x1=0x70000000, succeeds when x1=0x4000)
        // insn2: subs x0, x3, #1 (kills x0 + NZCV)
        // insn3: svc #0
        uint32_t c_insns[4] = {0xab020000u, 0xf9400024u, 0xf1000460u, 0xd4000001u};
        memcpy(img.mem + cold_pc, c_insns, sizeof(c_insns));
#elif defined(IRJIT_GUEST_X86_64)
        // insn0: add rax, rdx    (48 01 d0 -> sets RAX + CF/PF/AF/ZF/SF/OF, ALL marked IR_OP_COLD!)
        // insn1: mov r8, [rdi]   (4c 8b 07 -> faults when rdi=0x70000000, succeeds when rdi=0x4000)
        // insn2: sub rax, rcx    (48 29 c8 -> kills RAX + CF/PF/AF/ZF/SF/OF)
        // insn3: syscall         (0f 05)
        uint8_t c_insns[11] = {0x48, 0x01, 0xd0, 0x4c, 0x8b, 0x07, 0x48, 0x29, 0xc8, 0x0f, 0x05};
        memcpy(img.mem + cold_pc, c_insns, sizeof(c_insns));
#endif
        uint64_t mval = UINT64_C(0xdeadbeefcafebabe);
        memcpy(img.mem + 0x4000u, &mval, 8);
        IrBlock cb; ir_block_init(&cb, guest);
        lift_image(guest_lift, &img, &cb, cold_pc);
        int saw_cold = 0;
        for (uint32_t i = 0; i < cb.nops; ++i) if (cb.ops[i].flags & IR_OP_COLD) saw_cold = 1;
        if (!saw_cold) rc = -20;
        IrInterp inp; ir_interp_init(&inp);
        uint64_t addrs[2] = {0x70000000ULL, 0x4000ULL};
        for (int t = 0; t < 2 && rc == 0; ++t) {
#if defined(IRJIT_GUEST_AARCH64)
            AArch64CpuState rst, jst;
            aarch64_cpu_state_init(&rst, NULL);
            rst.pc = cold_pc;
            rst.x[0] = UINT64_C(0x7fffffffffffffff);
            rst.x[1] = addrs[t];
            rst.x[2] = 3u; // triggers signed overflow V=1 + N=1 on ADDS!
            rst.x[3] = 0x55u;
#elif defined(IRJIT_GUEST_X86_64)
            X86CpuState rst, jst;
            x86_cpu_state_init(&rst, NULL);
            rst.rip = cold_pc;
            rst.gpr[X86_RAX] = UINT64_C(0x7fffffffffffffff);
            rst.gpr[X86_RDI] = addrs[t];
            rst.gpr[X86_RDX] = 4u; // triggers OF=1, SF=1, AF=1, PF=1/0 on ADD!
            rst.gpr[X86_RCX] = 0x55u;
#endif
            jst = rst;
            IrExit rex = {0}, jex = {0};
            ir_interp_run(&inp, &cb, &rst, &mem, &rex);
            ir_jit_step(&jit, &host, &jst, &mem, &jex);
            if (rex.kind != jex.kind || rex.pc != jex.pc || rex.info != jex.info ||
                !states_equal(&rst, &jst, (uint64_t)(9000 + t), cold_pc)) {
                rc = -21 - t;
            }
        }
        ir_interp_destroy(&inp);
        ir_block_destroy(&cb);
    }
    // d) Adversarial FP canonical NaN / FTOSI saturation / V128 aligned-fault & SIMD ops vs ir_interp
    if (rc == 0) {
        static const uint64_t fp64_cases[] = {
            UINT64_C(0x0000000000000000), UINT64_C(0x8000000000000000), // +0.0, -0.0
            UINT64_C(0x3ff8000000000000), UINT64_C(0xc004000000000000), // 1.5, -2.5
            UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000), // +Inf, -Inf
            UINT64_C(0x7ff8000000001234), UINT64_C(0xfff8000000005678), // +QNaN(payload), -QNaN(payload)
            UINT64_C(0x41e0000000000000), UINT64_C(0xc1e0000000000000), // +2^31, -2^31
            UINT64_C(0x43e0000000000000), UINT64_C(0xc3e0000000000000), // +2^63, -2^63
            UINT64_C(0x0000000000000001),                               // subnormal
        };
        IrInterp inp; ir_interp_init(&inp);
        for (size_t ca = 0; ca < sizeof(fp64_cases)/sizeof(fp64_cases[0]) && rc == 0; ++ca) {
            uint64_t xa = fp64_cases[ca];
            uint64_t xb = fp64_cases[(ca * 3 + 1) % (sizeof(fp64_cases)/sizeof(fp64_cases[0]))];
            IrBlock fb; ir_block_init(&fb, guest);
            ir_block_reset(&fb, 0x3900);
            ir_begin_insn(&fb, 0x3900);
            IrValue a = ir_const(&fb, IR_I64, xa), b = ir_const(&fb, IR_I64, xb);
            IrValue af = ir_conv(&fb, IR_FCVT, IR_I32, a), bf = ir_conv(&fb, IR_FCVT, IR_I32, b);
            uint64_t out_va = 0x4200u, ipc = 0x3900u;
            IrValue r0 = ir_bin(&fb, IR_FADD, a, b);
            IrValue r1 = ir_bin(&fb, IR_FSUB, a, b);
            IrValue r2 = ir_bin(&fb, IR_FMUL, a, b);
            IrValue r3 = ir_bin(&fb, IR_FDIV, a, b);
            IrValue r4 = ir_un(&fb, IR_FSQRT, a);
            IrValue r5 = ir_conv(&fb, IR_FTOSI, IR_I64, a);
            IrValue r6 = ir_conv(&fb, IR_ZEXT, IR_I64, ir_conv(&fb, IR_FTOSI, IR_I32, a));
            IrValue r7 = ir_conv(&fb, IR_FCVT, IR_I64, ir_bin(&fb, IR_FDIV, af, bf));
            IrValue c_eq = ir_cmp(&fb, IR_FEQ, a, b);
            IrValue c_lt = ir_cmp(&fb, IR_FLT, a, b);
            IrValue c_le = ir_cmp(&fb, IR_FLE, a, b);
            IrValue c_pack = ir_bin(&fb, IR_OR, c_eq,
                             ir_bin(&fb, IR_OR, ir_bin(&fb, IR_SHL, c_lt, ir_const(&fb, IR_I32, 1)),
                                    ir_bin(&fb, IR_SHL, c_le, ir_const(&fb, IR_I32, 2))));
            IrValue r8 = ir_conv(&fb, IR_ZEXT, IR_I64, c_pack);
            // V128 ops: VSPLAT, VBSHL(5), VBSHR(3), VADD(2), VSHLI/VSARI/VSHRI, VSHUF32(0x1b), VMOVMSK8
            IrValue va = ir_vec(&fb, IR_VSPLAT, 2, ir_conv(&fb, IR_TRUNC, IR_I32, a), IR_NONE);
            IrValue vb = ir_vec_imm(&fb, IR_VBSHL, va, 5);
            IrValue vc = ir_vec_imm(&fb, IR_VBSHR, vb, 3);
            IrValue vd = ir_vec(&fb, IR_VADD, 2, va, vc);
            vd = ir_bin(&fb, IR_XOR, ir_vec(&fb, IR_VSHLI, 2, vd, ir_const(&fb, IR_I64, 7)),
                        ir_vec(&fb, IR_VSARI, 2, vd, ir_const(&fb, IR_I64, 3)));
            vd = ir_bin(&fb, IR_XOR, vd, ir_vec(&fb, IR_VSHRI, 2, vd, ir_const(&fb, IR_I64, 99)));
            IrValue ve = ir_vec_imm(&fb, IR_VSHUF32, vd, 0x1bu);
            IrValue vm = ir_vec_imm(&fb, IR_VMOVMSK8, ve, 0);
            ir_store(&fb, ir_const(&fb, IR_I64, 0x4100u), ve, IR_MEM_ALIGNED);
            ir_begin_insn(&fb, ipc += 4);
            IrValue vl = ir_load(&fb, IR_V128, ir_const(&fb, IR_I64, 0x4100u), IR_MEM_ALIGNED);
            IrValue r9 = ir_conv(&fb, IR_TRUNC, IR_I64, vl);
            IrValue r10 = ir_conv(&fb, IR_ZEXT, IR_I64, vm);
            IrValue outs[11] = {r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10};
            for (unsigned q = 0; q < 11; ++q) {
                ir_begin_insn(&fb, ipc += 4);
                ir_store(&fb, ir_const(&fb, IR_I64, out_va + q * 8u), outs[q], 0);
            }
            ir_term_jump(&fb, 0x5000);
            char why[128] = {0};
            if (ir_check(&fb, why, sizeof(why)) != 0) {
                fprintf(stderr, "FP/V128 test IR malformed: %s\n", why);
                rc = -25;
                ir_block_destroy(&fb);
                break;
            }

            size_t emitted = 0;
            host_begin_write(arena, 65536, NULL);
            int erc = host_ir_emit(&fb, arena, 65536, &emitted);
            host_end_write(arena, erc == 0 ? emitted : 0, NULL);
            if (erc != 0) { rc = -23; ir_block_destroy(&fb); break; }
            uint8_t *rst = (uint8_t *)calloc(1, guest->state_size);
            uint8_t *jst = (uint8_t *)calloc(1, guest->state_size);
            uint8_t ref_out[88] = {0}, jit_out[88] = {0};
            IrExit rex = {0}, jex = {0};
            memset(img.mem + out_va, 0, 88);
            ir_interp_run(&inp, &fb, rst, &mem, &rex);
            memcpy(ref_out, img.mem + out_va, 88);
            memset(img.mem + out_va, 0xff, 88);
            uint64_t *vals = (uint64_t *)calloc((size_t)fb.nops * 2u, sizeof(uint64_t));
            IrJitFastCtx *dctx = (IrJitFastCtx *)calloc(1, sizeof(*dctx));
            ir_jit_tlb_flush(dctx); ir_jit_chain_flush(dctx);
            dctx->exit = &jex; dctx->values = vals;
            ((IrJitBlockFn)(uintptr_t)arena)(jst, &mem, &jex, vals, dctx);
            memcpy(jit_out, img.mem + out_va, 88);
            if (memcmp(ref_out, jit_out, 88) != 0) {
                fprintf(stderr, "FP/V128 ADVERSARIAL MISMATCH at case %zu (xa=0x%llx xb=0x%llx)\n",
                        ca, (unsigned long long)xa, (unsigned long long)xb);
                for (int q = 0; q < 11; ++q) {
                    uint64_t rv, jv;
                    memcpy(&rv, ref_out + q * 8, 8);
                    memcpy(&jv, jit_out + q * 8, 8);
                    if (rv != jv)
                        fprintf(stderr, "  slot %d: ref=0x%016llx jit=0x%016llx\n",
                                q, (unsigned long long)rv, (unsigned long long)jv);
                }
                rc = -24;
            }
            free(dctx); free(vals); free(rst); free(jst);
            ir_block_destroy(&fb);
        }
        ir_interp_destroy(&inp);
    }
    // e) Unmapped / NX fetch fault (read_code == 0 -> IR_TRAP_FETCH) must exit cleanly and never stick in cache
    if (rc == 0) {
        uint64_t fetch_fault_pc = 0xf000u;
        size_t saved_sz = img.size;
        img.size = fetch_fault_pc; // fetch_fault_pc is now unmapped (guest_read_code returns 0)
        mem.limit = img.size;
        IrExit fex = {0};
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState fst; aarch64_cpu_state_init(&fst, NULL);
        fst.pc = fetch_fault_pc;
        if (ir_jit_step(&jit, &host, &fst, &mem, &fex) != 0 ||
            fex.kind != IR_EXIT_TRAP || fex.trap != IR_TRAP_FETCH || fex.pc != fetch_fault_pc) {
            rc = -26;
        }
        // Simulate SIGSEGV handler mapping executable code at fetch_fault_pc without even needing a flush:
        img.size = saved_sz;
        mem.limit = img.size;
        memcpy(img.mem + fetch_fault_pc, insn_v2, sizeof(insn_v2));
        fst.pc = fetch_fault_pc; fst.x[0] = 0;
        memset(&fex, 0, sizeof(fex));
        if (rc == 0 && (ir_jit_step(&jit, &host, &fst, &mem, &fex) != 0 ||
                        fex.kind != IR_EXIT_SYSCALL || fst.x[0] != 0x2222u)) {
            rc = -27;
        }
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState fst; x86_cpu_state_init(&fst, NULL);
        fst.rip = fetch_fault_pc;
        if (ir_jit_step(&jit, &host, &fst, &mem, &fex) != 0 ||
            fex.kind != IR_EXIT_TRAP || fex.trap != IR_TRAP_FETCH || fex.pc != fetch_fault_pc) {
            rc = -26;
        }
        img.size = saved_sz;
        mem.limit = img.size;
        memcpy(img.mem + fetch_fault_pc, insn_v2, sizeof(insn_v2));
        fst.rip = fetch_fault_pc; fst.gpr[X86_RAX] = 0;
        memset(&fex, 0, sizeof(fex));
        if (rc == 0 && (ir_jit_step(&jit, &host, &fst, &mem, &fex) != 0 ||
                        fex.kind != IR_EXIT_SYSCALL || fst.gpr[X86_RAX] != 0x2222u)) {
            rc = -27;
        }
#endif
    }
    // f) Adversarial RAS chain-index collision (`col_pc` shares `ret_pc`'s `ir_jit_chain_index`, whatever
    //    the table's size)
    //    both BEFORE `ret_pc` is compiled (must NOT poison RAS with collider's body!) and AFTER `ret_pc`
    //    is compiled (RAS hit must survive chain eviction!), plus SMC overwrite of `ret_pc` (`slot_unlink_chain`).
    if (rc == 0) {
        uint64_t caller_pc = 0x6000u;
        uint64_t callee_pc = 0x6200u;
#if defined(IRJIT_GUEST_AARCH64)
        uint64_t ret_pc = caller_pc + 4u;
        uint64_t col_pc = ret_pc ^ ((UINT64_C(1) << (IR_JIT_CHAIN_BITS + 2)) | 4u);
        uint32_t code_caller[3] = {0x94000080u, 0xd28eee00u, 0xd4000001u}; // bl +0x200; movz x0,#0x7770; svc #0
        uint32_t code_callee[1] = {0xd65f03c0u};                           // ret
        uint32_t code_col[2]    = {0xd29bd5a0u, 0xd4000001u};              // movz x0,#0xdead; svc #0
        uint32_t code_ret_smc[2]= {0xd2911100u, 0xd4000001u};              // movz x0,#0x8888; svc #0
        memcpy(img.mem + caller_pc, code_caller, sizeof(code_caller));
        memcpy(img.mem + callee_pc, code_callee, sizeof(code_callee));
        memcpy(img.mem + col_pc, code_col, sizeof(code_col));
#elif defined(IRJIT_GUEST_X86_64)
        uint64_t ret_pc = caller_pc + 5u;
        uint64_t col_pc = ret_pc ^ ((UINT64_C(1) << (IR_JIT_CHAIN_BITS + 2)) | 4u);
        uint8_t code_caller[12] = {0xe8, 0xfb, 0x01, 0x00, 0x00, 0xb8, 0x70, 0x77, 0x00, 0x00, 0x0f, 0x05};
        uint8_t code_callee[1]  = {0xc3};
        uint8_t code_col[7]     = {0xb8, 0xad, 0xde, 0x00, 0x00, 0x0f, 0x05};
        uint8_t code_ret_smc[7] = {0xb8, 0x88, 0x88, 0x00, 0x00, 0x0f, 0x05};
        memcpy(img.mem + caller_pc, code_caller, sizeof(code_caller));
        memcpy(img.mem + callee_pc, code_callee, sizeof(code_callee));
        memcpy(img.mem + col_pc, code_col, sizeof(code_col));
#endif
        if (ir_jit_chain_index(ret_pc) != ir_jit_chain_index(col_pc)) rc = -28;
        IrCacheHost ro_host = host;
        ro_host.writable = NULL; // enable fast->chain + fast->ras publishing
        ir_jit_flush(&jit);
        for (int pass = 0; pass < 3 && rc == 0; ++pass) {
            IrExit rex = {0}; uint64_t ran = 0;
#if defined(IRJIT_GUEST_AARCH64)
            AArch64CpuState cst; aarch64_cpu_state_init(&cst, NULL);
            cst.sp = 0xe000u; cst.pc = col_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 || cst.x[0] != 0xdeadu) { rc = -29; break; }
            cst.pc = caller_pc; cst.x[0] = 0;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                rex.kind != IR_EXIT_SYSCALL || cst.x[0] != 0x7770u) { rc = -30; break; }
#elif defined(IRJIT_GUEST_X86_64)
            X86CpuState cst; x86_cpu_state_init(&cst, NULL);
            cst.gpr[X86_RSP] = 0xe000u; cst.rip = col_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 || cst.gpr[X86_RAX] != 0xdeadu) { rc = -29; break; }
            cst.rip = caller_pc; cst.gpr[X86_RAX] = 0;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                rex.kind != IR_EXIT_SYSCALL || cst.gpr[X86_RAX] != 0x7770u) { rc = -30; break; }
#endif
        }
        // 1) Mid-call IrJitSlot eviction (`slot_unlink_chain` WITHOUT gen bump or arena flush!)
        //    must scrub `ret_pc` from `fast->ras` before `s->block` is recycled:
        if (rc == 0) {
            IrExit rex = {0}; uint64_t ran = 0;
#if defined(IRJIT_GUEST_AARCH64)
            AArch64CpuState cst; aarch64_cpu_state_init(&cst, NULL);
            cst.sp = 0xe000u; cst.pc = caller_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 1, &ran, &rex) != 0 || cst.pc != callee_pc) rc = -31;
#elif defined(IRJIT_GUEST_X86_64)
            X86CpuState cst; x86_cpu_state_init(&cst, NULL);
            cst.gpr[X86_RSP] = 0xe000u; cst.rip = caller_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 1, &ran, &rex) != 0 || cst.rip != callee_pc) rc = -31;
#endif
            uint32_t top_slot = jit.fast.ras_top & (IR_JIT_RAS_SIZE - 1u);
            if (rc == 0 && (jit.fast.ras[top_slot].pc != ret_pc || jit.fast.ras[top_slot].body == 0)) {
                rc = -32;
            }
            // Evict `ret_pc` from the 64-slot (16 sets of IR_JIT_WAYS) cache by stepping 160 distinct blocks (zero arena flushes):
            uint64_t flushes_before = jit.stats.arena_flushes;
            for (uint32_t e = 0; rc == 0 && e < 160u && jit.fast.ras[top_slot].body != 0; ++e) {
                uint64_t epc = 0x8000u + (uint64_t)e * 16u;
                IrExit eex = {0};
#if defined(IRJIT_GUEST_AARCH64)
                memcpy(img.mem + epc, insn_v1, sizeof(insn_v1));
                AArch64CpuState est; aarch64_cpu_state_init(&est, NULL); est.pc = epc;
                if (ir_jit_step(&jit, &ro_host, &est, &mem, &eex) != 0) rc = -33;
#elif defined(IRJIT_GUEST_X86_64)
                memcpy(img.mem + epc, insn_v1, sizeof(insn_v1));
                X86CpuState est; x86_cpu_state_init(&est, NULL); est.rip = epc;
                if (ir_jit_step(&jit, &ro_host, &est, &mem, &eex) != 0) rc = -33;
#endif
            }
            if (rc == 0 && (jit.fast.ras[top_slot].body != 0 || jit.stats.arena_flushes != flushes_before)) {
                rc = -34;
            }
            // Overwrite `ret_pc` and resume `callee_pc` (`RET`): must NOT jump to evicted slot, must execute new `0x8888`!
            if (rc == 0) {
                memcpy(img.mem + ret_pc, code_ret_smc, sizeof(code_ret_smc));
#if defined(IRJIT_GUEST_AARCH64)
                if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                    rex.kind != IR_EXIT_SYSCALL || cst.x[0] != 0x8888u) rc = -35;
#elif defined(IRJIT_GUEST_X86_64)
                if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                    rex.kind != IR_EXIT_SYSCALL || cst.gpr[X86_RAX] != 0x8888u) rc = -35;
#endif
            }
        }
        // 2) `mprotect` `map_gen` bump (`sync_fast_ctx`) must also flush `fast->ras`:
        if (rc == 0) {
            memcpy(img.mem + caller_pc, code_caller, sizeof(code_caller));
            atomic_fetch_add(&gen, 1u);
            IrExit rex = {0}; uint64_t ran = 0;
#if defined(IRJIT_GUEST_AARCH64)
            AArch64CpuState cst; aarch64_cpu_state_init(&cst, NULL);
            cst.sp = 0xe000u; cst.pc = caller_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                rex.kind != IR_EXIT_SYSCALL || cst.x[0] != 0x7770u) rc = -36;
#elif defined(IRJIT_GUEST_X86_64)
            X86CpuState cst; x86_cpu_state_init(&cst, NULL);
            cst.gpr[X86_RSP] = 0xe000u; cst.rip = caller_pc;
            if (ir_jit_run(&jit, &ro_host, &cst, &mem, 16, &ran, &rex) != 0 ||
                rex.kind != IR_EXIT_SYSCALL || cst.gpr[X86_RAX] != 0x7770u) rc = -36;
#endif
        }
    }
#if defined(IRJIT_GUEST_AARCH64)
    // Blocks linked through link slots (refactor/56-host-emit.md, section 7, "块出口"; the x86-64 emitter
    // makes them, and where no emitter does the same answers are still the right ones): a link
    // must not outlive what it leads to, the budget must bound a loop of links exactly, and a step
    // must stop at each block.
    if (rc == 0) {
        IrCacheHost lk_host = host;
        lk_host.writable = NULL; // code that cannot change without the generation: blocks may chain
        const uint64_t a_pc = 0x7800u, b_pc = 0x7900u, p_pc = 0x7a00u, q_pc = 0x7b00u;
        const uint64_t r_pc = 0x7c00u, t1_pc = 0x7d00u, t2_pc = 0x7e00u;
        // Conditional branches on x3, which is 0: a block does not end at an unconditional one.
        const uint32_t code_a[3] = {0xb4000803u, 0xd28eeee0u, 0xd4000001u}; // cbz x3,B; movz x0,#0x7777; svc #0
        const uint32_t code_v1[2] = {0xd2822220u, 0xd4000001u}; // movz x0,#0x1111; svc #0
        const uint32_t code_v2[2] = {0xd2844440u, 0xd4000001u}; // movz x0,#0x2222; svc #0
        const uint32_t code_v3[2] = {0xd2866660u, 0xd4000001u}; // movz x0,#0x3333; svc #0
        const uint32_t code_p[2] = {0x91000421u, 0xb40007e3u};  // add x1,x1,#1; cbz x3,Q
        const uint32_t code_q[1] = {0xb4fff803u};               // cbz x3,P
        const uint32_t code_r[1] = {0xd61f0040u};               // br x2
        memcpy(img.mem + a_pc, code_a, sizeof(code_a));
        memcpy(img.mem + b_pc, code_v1, sizeof(code_v1));
        memcpy(img.mem + p_pc, code_p, sizeof(code_p));
        memcpy(img.mem + q_pc, code_q, sizeof(code_q));
        memcpy(img.mem + r_pc, code_r, sizeof(code_r));
        memcpy(img.mem + t1_pc, code_v1, sizeof(code_v1));
        memcpy(img.mem + t2_pc, code_v2, sizeof(code_v2));
        atomic_fetch_add(&gen, 1u);
        ir_jit_flush(&jit);
        AArch64CpuState lst;
        IrExit lex = {0};
        uint64_t lran = 0;
#define LK_RUN(start, max) \
    (aarch64_cpu_state_init(&lst, NULL), lst.sp = 0xe000u, lst.pc = (start), lst.x[2] = lk_x2, \
     ir_jit_run(&jit, &lk_host, &lst, &mem, (max), &lran, &lex))
        uint64_t lk_x2 = 0;
        // Steps other blocks until the slot of the block at `target` is taken (its entry of the
        // chain table goes then), without a change of generation or a flush of the arena.
        uint32_t lk_fill = 0;
#define LK_EVICT(target) \
    do { \
        uint32_t cidx_ = ir_jit_chain_index(target); \
        uint64_t flushes_ = jit.stats.arena_flushes; \
        if (jit.fast.chain[cidx_].pc != (target)) rc = -44; \
        for (uint32_t e_ = 0; rc == 0 && e_ < 400u && jit.fast.chain[cidx_].pc == (target); ++e_, ++lk_fill) { \
            uint64_t epc_ = 0x9000u + (uint64_t)(lk_fill % 800u) * 16u; \
            IrExit eex_ = {0}; \
            AArch64CpuState est_; \
            memcpy(img.mem + epc_, code_v1, sizeof(code_v1)); \
            aarch64_cpu_state_init(&est_, NULL); \
            est_.pc = epc_; \
            if (ir_jit_step(&jit, &lk_host, &est_, &mem, &eex_) != 0) rc = -33; \
        } \
        if (rc == 0 && (jit.fast.chain[cidx_].pc == (target) || jit.stats.arena_flushes != flushes_)) rc = -45; \
    } while (0)
        // a) A's jump to B links; the third run goes through both blocks in one entry.
        uint64_t links0 = jit.stats.links_made;
        for (int pass = 0; pass < 3 && rc == 0; ++pass) {
            if (LK_RUN(a_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x1111u) rc = -40;
        }
        if (rc == 0 && lran != 2) rc = -41;
        if (rc == 0 && jit.link_exits && jit.stats.links_made == links0) rc = -42;
        // B changes and the generation says so (mprotect, munmap, exec): A must reach the new B.
        if (rc == 0) {
            memcpy(img.mem + b_pc, code_v2, sizeof(code_v2));
            atomic_fetch_add(&gen, 1u);
            for (int pass = 0; pass < 3 && rc == 0; ++pass) {
                if (LK_RUN(a_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x2222u) rc = -43;
            }
        }
        // b) B's slot is taken for other blocks with no change of generation: the link A holds to
        //    its code must go with it, or A would run what the slot held (B is rewritten here only
        //    so that the two can be told apart).
        if (rc == 0) {
            LK_EVICT(b_pc);
            if (rc == 0) {
                memcpy(img.mem + b_pc, code_v3, sizeof(code_v3));
                if (LK_RUN(a_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x3333u) rc = -46;
            }
        }
        // c) Every block of the JIT is dropped: nothing linked before is used after.
        if (rc == 0) {
            ir_jit_flush(&jit);
            memcpy(img.mem + b_pc, code_v1, sizeof(code_v1));
            for (int pass = 0; pass < 3 && rc == 0; ++pass) {
                if (LK_RUN(a_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x1111u) rc = -47;
            }
        }
        // d) A loop of two linked blocks: the budget stops it after exactly as many blocks as
        //    asked, with the state of that point, and a step runs one block.
        if (rc == 0) {
            for (int pass = 0; pass < 3 && rc == 0; ++pass) {
                if (LK_RUN(p_pc, 64) != 0 || lran != 64 || lex.kind != IR_EXIT_JUMP || lst.x[1] != 32u ||
                    lst.pc != p_pc) rc = -48;
            }
            if (rc == 0 && (LK_RUN(p_pc, 101) != 0 || lran != 101 || lex.kind != IR_EXIT_JUMP ||
                            lst.x[1] != 51u || lst.pc != q_pc)) rc = -49;
            if (rc == 0 && (ir_jit_run(&jit, &lk_host, &lst, &mem, 1, &lran, &lex) != 0 || lran != 1 ||
                            lst.x[1] != 51u || lst.pc != p_pc)) rc = -50;
            if (rc == 0 && (ir_jit_step(&jit, &lk_host, &lst, &mem, &lex) != 0 || lex.kind != IR_EXIT_JUMP ||
                            lst.x[1] != 52u || lst.pc != q_pc)) rc = -51;
            if (rc == 0 && (ir_jit_step(&jit, &lk_host, &lst, &mem, &lex) != 0 || lst.x[1] != 52u ||
                            lst.pc != p_pc)) rc = -52;
            if (rc == 0 && (ir_jit_run(&jit, &lk_host, &lst, &mem, 4, &lran, &lex) != 0 || lran != 4 ||
                            lst.x[1] != 54u || lst.pc != p_pc)) rc = -53;
        }
        // e) One indirect jump, its target alternating: the site remembers one target and must
        //    not take it for the other; then a remembered target changes.
        if (rc == 0) {
            for (int pass = 0; pass < 8 && rc == 0; ++pass) {
                int second = (pass >> 1) & 1; // T1 T1 T2 T2 T1 T1 T2 T2
                lk_x2 = second ? t2_pc : t1_pc;
                if (LK_RUN(r_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL ||
                    lst.x[0] != (second ? 0x2222u : 0x1111u)) rc = -54;
            }
            if (rc == 0) {
                memcpy(img.mem + t2_pc, code_v3, sizeof(code_v3));
                atomic_fetch_add(&gen, 1u);
                lk_x2 = t2_pc;
                if (LK_RUN(r_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x3333u) rc = -55;
                lk_x2 = t1_pc;
                if (rc == 0 && (LK_RUN(r_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x1111u)) rc = -56;
            }
            // The remembered target's slot taken with no change of generation, as in b).
            if (rc == 0) {
                lk_x2 = t1_pc;
                for (int pass = 0; pass < 3 && rc == 0; ++pass) {
                    if (LK_RUN(r_pc, 16) != 0 || lst.x[0] != 0x1111u) rc = -57;
                }
                if (rc == 0) LK_EVICT(t1_pc);
                if (rc == 0) {
                    memcpy(img.mem + t1_pc, code_v2, sizeof(code_v2));
                    if (LK_RUN(r_pc, 16) != 0 || lex.kind != IR_EXIT_SYSCALL || lst.x[0] != 0x2222u) rc = -59;
                }
            }
        }
#undef LK_EVICT
#undef LK_RUN
    }
#endif
    ir_jit_destroy(&jit);
    // Audit regressions: unaligned code_buf must be rejected; destroyed IrJit must safely fail step/run
    if (rc == 0) {
        IrJit bad_jit;
        if (ir_jit_init(&bad_jit, host_ir_emit, arena + 1, 65535, &eops, 6) == 0) {
            ir_jit_destroy(&bad_jit);
            rc = -5;
        }
        IrExit dummy_ex = {0};
        if (ir_jit_step(&jit, &host, &st, &mem, &dummy_ex) == 0) rc = -6;
    }
    munmap(arena, 65536);
    free(img.mem);
    return rc;
}

static int run_arena_flush_stress(const char *elf_path, const char *want_msg, uint64_t *out_flushes) {
    GuestImage img;
    if (load_elf(elf_path, &img) != 0) return -1;
#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState st; aarch64_cpu_state_init(&st, NULL);
    st.pc = img.entry; st.sp = GUEST_ARENA_SIZE - 4096u;
    const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState st; x86_cpu_state_init(&st, NULL);
    st.rip = img.entry; st.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
    const IrGuest *guest = &x86_ir_guest;
#endif
    _Atomic uint64_t gen = 1;
    IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = mem_read, .write = mem_write};
    IrCacheHost host = {.ctx = &img, .guest = guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen, .owner = 1};
    uint8_t *arena = alloc_exec(8192u);
    IrJit jit;
    IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
    if (!arena || ir_jit_init(&jit, host_ir_emit, arena, 8192u, &eops, 6) != 0) { free(img.mem); return -2; }
    ir_jit_enable_fast(&jit, NULL, NULL);
    int rc = 0;
    while (!img.exited) {
        IrExit ex; uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 100000, &ran, &ex) != 0) { rc = -3; break; }
        if (ex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img, &st)) break; }
        else if (ex.kind != IR_EXIT_JUMP) { rc = -4; break; }
    }
    if (rc == 0 && (img.exit_code != 42 || strcmp(img.out_buf, want_msg) != 0 || jit.stats.arena_flushes == 0)) rc = -5;
    if (out_flushes) *out_flushes = jit.stats.arena_flushes;
    ir_jit_destroy(&jit);
    munmap(arena, 8192u);
    free(img.mem);
    return rc;
}

typedef struct {
    uint64_t code_lo, code_hi;
    uint64_t ino;
} TestShareRegion;

static int test_share_key_cb(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out) {
    const TestShareRegion *r = (const TestShareRegion *)ctx;
    size_t span = len ? len : 1u;
    if (pc < r->code_lo || span > r->code_hi - pc) return 0;
    *out = (IrJitShareKey){
        .dev = 0x1234u,
        .ino = r->ino,
        .file_size = r->code_hi - r->code_lo,
        .mtime_ns = UINT64_C(1700000000123456789),
        .ctime_ns = UINT64_C(1700000000123456789),
        .file_offset = pc - r->code_lo,
        .pc = pc,
        .flavor = 0x77u,
    };
    return 1;
}

// Cross-process shared code cache test (under ASan/UBSan):
//  1) Process 1 compiles & publishes all read-only ELF blocks, then is completely destroyed & freed.
//  2) Process 2 runs in a separate GuestImage + tiny 8 KiB private arena -> 100% shared_hits, 0 compiles!
//  3) Process 3 maps mutated bytes under the exact same file key (DT_TEXTREL / racily-dirty simulation)
//     -> byte verification rejects stale shared entry (shared_hits == 0) and runs mutated code!
static int test_ir_jit_share(const char *elf_path, const char *want_msg) {
    size_t meta_cap = 2u * 1024u * 1024u;
    size_t code_cap = 512u * 1024u;
    void *meta_buf = NULL;
    if (posix_memalign(&meta_buf, 16, meta_cap) != 0 || !meta_buf) return -1;
    uint8_t *code_buf = alloc_exec(code_cap);
    if (!code_buf) { free(meta_buf); return -2; }

    IrJitShareExecOps sops = {.begin_write = host_begin_write, .end_write = host_end_write};
    IrJitShare share;
    if (ir_jit_share_init(&share, (uint8_t *)meta_buf, meta_cap, code_buf, code_cap, &sops) != 0) {
        munmap(code_buf, code_cap); free(meta_buf); return -3;
    }
    // Publishing records the code's relocations, as the workers do; the x86-64 emitter makes the
    // AArch64 front end's blocks movable, kept by file and offset (ir_jit_share.h).
#if defined(IRJIT_GUEST_AARCH64) && defined(__x86_64__)
    ir_jit_share_set_reloc_emitter(&share, host_ir_emit_reloc, 1);
#else
    ir_jit_share_set_reloc_emitter(&share, host_ir_emit_reloc, 0);
#endif
    IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};

    uint64_t p1_shared_compiled = 0;
    uint64_t entry_pc = 0;
    TestShareRegion reg = {.code_lo = 0, .code_hi = 0x800000u, .ino = 0x998877u};

    // Process 1: cold compile & publish, then completely destroy jit1 & img1 (ASan UAF check on &entry->block!)
    {
        GuestImage img1;
        if (load_elf(elf_path, &img1) != 0) { munmap(code_buf, code_cap); free(meta_buf); return -4; }
        entry_pc = img1.entry;
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState st1; aarch64_cpu_state_init(&st1, NULL);
        st1.pc = img1.entry; st1.sp = GUEST_ARENA_SIZE - 4096u;
        const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState st1; x86_cpu_state_init(&st1, NULL);
        st1.rip = img1.entry; st1.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
        const IrGuest *guest = &x86_ir_guest;
#endif
        _Atomic uint64_t gen1 = 1;
        IrMemory mem1 = {.ctx = &img1, .delta = (uintptr_t)img1.mem, .limit = img1.size, .read = mem_read, .write = mem_write};
        IrCacheHost host1 = {.ctx = &img1, .guest = guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen1, .owner = 101};
        uint8_t *priv1 = alloc_exec(65536u);
        IrJit jit1;
        if (!priv1 || ir_jit_init(&jit1, host_ir_emit, priv1, 65536u, &eops, 10) != 0) {
            if (priv1) munmap(priv1, 65536u);
            free(img1.mem); munmap(code_buf, code_cap); free(meta_buf); return -5;
        }
        ir_jit_enable_fast(&jit1, NULL, NULL);
        ir_jit_attach_share(&jit1, &share, test_share_key_cb, &reg);
        int rc = 0;
        while (!img1.exited) {
            IrExit ex; uint64_t ran = 0;
            if (ir_jit_run(&jit1, &host1, &st1, &mem1, 100000, &ran, &ex) != 0) { rc = -6; break; }
            if (ex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img1, &st1)) break; }
            else if (ex.kind != IR_EXIT_JUMP) { rc = -7; break; }
        }
        p1_shared_compiled = jit1.stats.shared_compiled;
        if (rc == 0 && (img1.exit_code != 42 || strcmp(img1.out_buf, want_msg) != 0 || p1_shared_compiled == 0 ||
                        p1_shared_compiled != jit1.stats.jit_compiled)) rc = -8;
        ir_jit_destroy(&jit1);
        munmap(priv1, 65536u);
        free(img1.mem);
        if (rc != 0) { munmap(code_buf, code_cap); free(meta_buf); return rc; }
    }

    // Process 2: warm adopt in separate GuestImage + tiny 8 KiB private arena -> 0 compiles, 100% shared hits!
    {
        GuestImage img2;
        if (load_elf(elf_path, &img2) != 0) { munmap(code_buf, code_cap); free(meta_buf); return -9; }
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState st2; aarch64_cpu_state_init(&st2, NULL);
        st2.pc = img2.entry; st2.sp = GUEST_ARENA_SIZE - 4096u;
        const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState st2; x86_cpu_state_init(&st2, NULL);
        st2.rip = img2.entry; st2.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
        const IrGuest *guest = &x86_ir_guest;
#endif
        _Atomic uint64_t gen2 = 1;
        IrMemory mem2 = {.ctx = &img2, .delta = (uintptr_t)img2.mem, .limit = img2.size, .read = mem_read, .write = mem_write};
        IrCacheHost host2 = {.ctx = &img2, .guest = guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen2, .owner = 202};
        uint8_t *priv2 = alloc_exec(8192u);
        IrJit jit2;
        if (!priv2 || ir_jit_init(&jit2, host_ir_emit, priv2, 8192u, &eops, 10) != 0) {
            if (priv2) munmap(priv2, 8192u);
            free(img2.mem); munmap(code_buf, code_cap); free(meta_buf); return -10;
        }
        ir_jit_enable_fast(&jit2, NULL, NULL);
        ir_jit_attach_share(&jit2, &share, test_share_key_cb, &reg);
        int rc = 0;
        while (!img2.exited) {
            IrExit ex; uint64_t ran = 0;
            if (ir_jit_run(&jit2, &host2, &st2, &mem2, 100000, &ran, &ex) != 0) { rc = -11; break; }
            if (ex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img2, &st2)) break; }
            else if (ex.kind != IR_EXIT_JUMP) { rc = -12; break; }
        }
        if (rc == 0 && (img2.exit_code != 42 || strcmp(img2.out_buf, want_msg) != 0 ||
                        jit2.stats.jit_compiled != 0 || jit2.stats.shared_hits != p1_shared_compiled)) {
            rc = -13;
        }
        ir_jit_destroy(&jit2);
        munmap(priv2, 8192u);
        free(img2.mem);
        if (rc != 0) { munmap(code_buf, code_cap); free(meta_buf); return rc; }
    }

    // Process 3: adversarial DT_TEXTREL / mutated bytes at identical file key MUST NOT hit stale shared code!
    {
        GuestImage img3 = {0};
        img3.size = GUEST_ARENA_SIZE;
        img3.mem = (uint8_t *)calloc(1, img3.size);
        uint8_t *priv3 = alloc_exec(8192u);
        IrJit jit3;
        if (!img3.mem || !priv3 || ir_jit_init(&jit3, host_ir_emit, priv3, 8192u, &eops, 6) != 0) {
            if (priv3) munmap(priv3, 8192u);
            free(img3.mem); munmap(code_buf, code_cap); free(meta_buf); return -14;
        }
        ir_jit_enable_fast(&jit3, NULL, NULL);
        ir_jit_attach_share(&jit3, &share, test_share_key_cb, &reg);
        _Atomic uint64_t gen3 = 1;
        IrMemory mem3 = {.ctx = &img3, .delta = (uintptr_t)img3.mem, .limit = img3.size, .read = mem_read, .write = mem_write};
        IrExit ex3 = {0};
        int rc = 0;
#if defined(IRJIT_GUEST_AARCH64)
        uint32_t mut[2] = {0xd2866660u, 0xd4000001u}; // movz x0, #0x3333; svc #0
        memcpy(img3.mem + entry_pc, mut, sizeof(mut));
        AArch64CpuState st3; aarch64_cpu_state_init(&st3, NULL);
        st3.pc = entry_pc;
        IrCacheHost host3 = {.ctx = &img3, .guest = &aarch64_ir_guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen3, .owner = 303};
        if (ir_jit_step(&jit3, &host3, &st3, &mem3, &ex3) != 0 || ex3.kind != IR_EXIT_SYSCALL ||
            st3.x[0] != 0x3333u || jit3.stats.shared_hits != 0) rc = -15;
#elif defined(IRJIT_GUEST_X86_64)
        uint8_t mut[7] = {0xb8, 0x33, 0x33, 0x00, 0x00, 0x0f, 0x05}; // mov eax, 0x3333; syscall
        memcpy(img3.mem + entry_pc, mut, sizeof(mut));
        X86CpuState st3; x86_cpu_state_init(&st3, NULL);
        st3.rip = entry_pc;
        IrCacheHost host3 = {.ctx = &img3, .guest = &x86_ir_guest, .read_code = guest_read_code, .lift = guest_lift, .generation = &gen3, .owner = 303};
        if (ir_jit_step(&jit3, &host3, &st3, &mem3, &ex3) != 0 || ex3.kind != IR_EXIT_SYSCALL ||
            st3.gpr[X86_RAX] != 0x3333u || jit3.stats.shared_hits != 0) rc = -15;
#endif
        ir_jit_destroy(&jit3);
        munmap(priv3, 8192u);
        free(img3.mem);
        if (rc != 0) { munmap(code_buf, code_cap); free(meta_buf); return rc; }
    }

    munmap(code_buf, code_cap);
    free(meta_buf);
    return 0;
}

// What the threads of one address space share (IrJitSpace): a second thread takes the blocks the
// first found without asking the pool; a change of code elsewhere costs a kept block nothing; a
// change where a block lies ends what was found there, and the new bytes run.
static int space_run_image(const char *elf_path, const char *want_msg, IrJitShare *share, IrJitSpace *space,
                           TestShareRegion *reg, IrJit *jit, uint8_t *priv, size_t priv_cap, uint64_t owner,
                           int twice, uint64_t *entry_pc) {
    GuestImage img;
    if (load_elf(elf_path, &img) != 0) return -1;
    if (entry_pc) *entry_pc = img.entry;
    IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
    if (ir_jit_init(jit, host_ir_emit, priv, priv_cap, &eops, 14) != 0) { free(img.mem); return -2; }
    ir_jit_enable_fast(jit, NULL, NULL);
    ir_jit_attach_share(jit, share, test_share_key_cb, reg);
    ir_jit_attach_space(jit, space);
    int rc = 0;
    for (int round = 0; rc == 0 && round < (twice ? 2 : 1); ++round) {
        if (round == 1) {
            // Code changed where this program has none: nothing kept is read again.
            ir_jit_space_code_changed(space, 0x7000000u, 0x7001000u);
            GuestImage again;
            if (load_elf(elf_path, &again) != 0) { rc = -3; break; }
            free(img.mem);
            img = again;
        }
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState st; aarch64_cpu_state_init(&st, NULL);
        st.pc = img.entry; st.sp = GUEST_ARENA_SIZE - 4096u;
        const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState st; x86_cpu_state_init(&st, NULL);
        st.rip = img.entry; st.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
        const IrGuest *guest = &x86_ir_guest;
#endif
        IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = mem_read, .write = mem_write};
        IrCacheHost host = {.ctx = &img, .guest = guest, .read_code = guest_read_code, .lift = guest_lift,
                            .generation = &space->code.count, .owner = owner};
        uint64_t made = jit->stats.revalidations + jit->stats.shared_hits + jit->stats.space_hits + jit->stats.jit_compiled;
        while (!img.exited) {
            IrExit ex; uint64_t ran = 0;
            if (ir_jit_run(jit, &host, &st, &mem, 100000, &ran, &ex) != 0) { rc = -4; break; }
            if (ex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img, &st)) break; }
            else if (ex.kind != IR_EXIT_JUMP) { rc = -5; break; }
        }
        if (rc == 0 && (img.exit_code != 42 || strcmp(img.out_buf, want_msg) != 0)) rc = -6;
        if (rc == 0 && round == 1 &&
            made != jit->stats.revalidations + jit->stats.shared_hits + jit->stats.space_hits + jit->stats.jit_compiled)
            rc = -7;
    }
    free(img.mem);
    return rc;
}

static int test_ir_jit_space(const char *elf_path, const char *want_msg) {
    size_t meta_cap = 2u * 1024u * 1024u, code_cap = 512u * 1024u, priv_cap = 65536u;
    void *meta_buf = NULL;
    if (posix_memalign(&meta_buf, 16, meta_cap) != 0 || !meta_buf) return -20;
    uint8_t *code_buf = alloc_exec(code_cap), *priv = alloc_exec(priv_cap);
    IrJitShareExecOps sops = {.begin_write = host_begin_write, .end_write = host_end_write};
    IrJitShare share;
    IrJitSpace space;
    if (!code_buf || !priv || ir_jit_share_init(&share, (uint8_t *)meta_buf, meta_cap, code_buf, code_cap, &sops) != 0 ||
        ir_jit_space_init(&space, 12) != 0)
        return -21;
#if defined(IRJIT_GUEST_AARCH64) && defined(__x86_64__)
    ir_jit_share_set_reloc_emitter(&share, host_ir_emit_reloc, 1);
#else
    ir_jit_share_set_reloc_emitter(&share, host_ir_emit_reloc, 0);
#endif
    TestShareRegion reg = {.code_lo = 0, .code_hi = 0x800000u, .ino = 0x554433u};
    uint64_t entry_pc = 0;
    int rc = 0;
    IrJit first, second, third;
    // The first thread makes the blocks, and runs them again after a change elsewhere.
    rc = space_run_image(elf_path, want_msg, &share, &space, &reg, &first, priv, priv_cap, 11, 1, &entry_pc);
    uint64_t made = rc == 0 ? first.stats.shared_compiled : 0;
    if (rc == 0 && (made == 0 || first.stats.revalidations != 0)) rc = -22;
    if (rc > -2) ir_jit_destroy(&first);
    // The second takes them from what the first found: the pool is not asked.
    if (rc == 0) {
        rc = space_run_image(elf_path, want_msg, &share, &space, &reg, &second, priv, priv_cap, 12, 0, NULL);
        if (rc == 0 && (second.stats.space_hits != made || second.stats.shared_hits != 0 || second.stats.jit_compiled != 0))
            rc = -23;
        if (rc > -2) ir_jit_destroy(&second);
    }
    // Other code at the entry, and the change told: the new code runs, nothing found is taken.
    if (rc == 0) {
        GuestImage img = {0};
        img.size = GUEST_ARENA_SIZE;
        img.mem = (uint8_t *)calloc(1, img.size);
        IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
        if (!img.mem || ir_jit_init(&third, host_ir_emit, priv, priv_cap, &eops, 6) != 0) return -24;
        ir_jit_enable_fast(&third, NULL, NULL);
        ir_jit_attach_share(&third, &share, test_share_key_cb, &reg);
        ir_jit_attach_space(&third, &space);
        IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = mem_read, .write = mem_write};
        IrExit ex = {0};
        ir_jit_space_code_changed(&space, entry_pc, entry_pc + 8u);
#if defined(IRJIT_GUEST_AARCH64)
        uint32_t mut[2] = {0xd2866660u, 0xd4000001u}; // movz x0, #0x3333; svc #0
        memcpy(img.mem + entry_pc, mut, sizeof(mut));
        AArch64CpuState st; aarch64_cpu_state_init(&st, NULL);
        st.pc = entry_pc;
        IrCacheHost host = {.ctx = &img, .guest = &aarch64_ir_guest, .read_code = guest_read_code, .lift = guest_lift,
                            .generation = &space.code.count, .owner = 13};
        if (ir_jit_step(&third, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL || st.x[0] != 0x3333u ||
            third.stats.space_hits != 0 || third.stats.shared_hits != 0) rc = -25;
#elif defined(IRJIT_GUEST_X86_64)
        uint8_t mut[7] = {0xb8, 0x33, 0x33, 0x00, 0x00, 0x0f, 0x05}; // mov eax, 0x3333; syscall
        memcpy(img.mem + entry_pc, mut, sizeof(mut));
        X86CpuState st; x86_cpu_state_init(&st, NULL);
        st.rip = entry_pc;
        IrCacheHost host = {.ctx = &img, .guest = &x86_ir_guest, .read_code = guest_read_code, .lift = guest_lift,
                            .generation = &space.code.count, .owner = 13};
        if (ir_jit_step(&third, &host, &st, &mem, &ex) != 0 || ex.kind != IR_EXIT_SYSCALL || st.gpr[X86_RAX] != 0x3333u ||
            third.stats.space_hits != 0 || third.stats.shared_hits != 0) rc = -25;
#endif
        ir_jit_destroy(&third);
        free(img.mem);
    }
    ir_jit_space_destroy(&space);
    munmap(priv, priv_cap);
    munmap(code_buf, code_cap);
    free(meta_buf);
    return rc;
}

typedef struct {
    uint8_t *buf;
    size_t len, cap;
} MemStream;

static int share_ro_writable(void *c, uint64_t pc, size_t l) {
    (void)c;
    return !(pc >= 0x10000u && pc + l <= 0x80000u);
}

static int share_ro_key(void *c, uint64_t pc, size_t l, IrJitShareKey *ok) {
    (void)c;
    size_t sp = l ? l : 1u;
    if (pc < 0x10000u || pc + sp > 0x80000u) return 0;
    *ok = (IrJitShareKey){
        .dev = 0x11u, .ino = 0x2233u, .file_size = 0x70000u,
        .mtime_ns = 123456789u, .ctime_ns = 123456789u,
        .file_offset = pc - 0x10000u, .pc = pc, .flavor = 0x99u,
    };
    return 1;
}

static int ms_write(void *ctx, const void *src, size_t len) {
    MemStream *ms = (MemStream *)ctx;
    if (ms->len + len > ms->cap) {
        size_t nc = ms->cap ? ms->cap * 2u : 262144u;
        while (nc < ms->len + len) nc *= 2u;
        uint8_t *nb = (uint8_t *)realloc(ms->buf, nc);
        if (!nb) return -1;
        ms->buf = nb;
        ms->cap = nc;
    }
    memcpy(ms->buf + ms->len, src, len);
    ms->len += len;
    return 0;
}

typedef struct {
    uint64_t pc;
    uint64_t r[8];
    _Alignas(16) uint8_t v[10][16];
    _Alignas(16) uint8_t scratch[64];
} LoopPinState;

static uint64_t lp_clobber_vregs_fn(void *st_ptr, uint64_t tag, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    LoopPinState *s = (LoopPinState *)st_ptr;
    // Aggressively churn 16 live FP/SIMD values in C to clobber caller-saved XMM0..15 / upper bits of V8..V15!
    typedef uint64_t v2u64 __attribute__((vector_size(16)));
    volatile v2u64 tmp[16];
    for (unsigned k = 0; k < 16; ++k) {
        v2u64 x = {UINT64_C(0xdeadbeefcafebabe) ^ (k * 0x1111111111111111ULL),
                   UINT64_C(0x0123456789abcdef) ^ (tag + k * 0x2222222222222222ULL)};
        tmp[k] = x;
    }
    v2u64 acc = tmp[0] ^ tmp[8] ^ tmp[15];
    (void)acc;
    uint64_t lo0 = 0, hi7 = 0;
    memcpy(&lo0, s->v[0], 8);
    memcpy(&hi7, s->v[7] + 8, 8);
    hi7 ^= lo0 + tag;
    memcpy(s->v[7] + 8, &hi7, 8);
    return lo0 ^ hi7;
}

static const IrHelper lp_clobber_helper_def = {
    "lp_clobber_vregs", lp_clobber_vregs_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, 0, 1
};
static const IrHelper *const lp_helpers[1] = {&lp_clobber_helper_def};

static const IrGuest lp_guest = {
    .name = "loop-vpin-torture",
    .state_size = sizeof(LoopPinState),
    .pc_offset = (uint32_t)offsetof(LoopPinState, pc),
    .scratch_offset = (uint32_t)offsetof(LoopPinState, scratch),
    .scratch_size = 64,
    .helpers = lp_helpers,
    .helper_count = 1,
    .pinned_offsets = {
        (uint16_t)offsetof(LoopPinState, r[0]),
        (uint16_t)offsetof(LoopPinState, r[1]),
        (uint16_t)offsetof(LoopPinState, r[2]),
        (uint16_t)offsetof(LoopPinState, r[3]),
    },
    .pinned_count = 4,
    .vpinned_offsets = {
        (uint16_t)offsetof(LoopPinState, v[0]),
        (uint16_t)offsetof(LoopPinState, v[1]),
        (uint16_t)offsetof(LoopPinState, v[2]),
        (uint16_t)offsetof(LoopPinState, v[3]),
        (uint16_t)offsetof(LoopPinState, v[4]),
        (uint16_t)offsetof(LoopPinState, v[5]),
        (uint16_t)offsetof(LoopPinState, v[6]),
        (uint16_t)offsetof(LoopPinState, v[7]),
    },
    .vpinned_count = 8,
};

static size_t lp_read_code(void *ctx, uint64_t pc, uint8_t *buf, size_t max) {
    GuestImage *img = (GuestImage *)ctx;
    if (pc >= img->size) return 0;
    size_t avail = img->size - (size_t)pc;
    if (avail > max) avail = max;
    memcpy(buf, img->mem + pc, avail);
    return avail;
}

static int lp_writable(void *ctx, uint64_t pc, size_t len) {
    (void)ctx;
    (void)len;
    return pc >= 0x5000u; // 0x1000..0x4fff RX (!writable); 0x5000+ RWX (SMC!)
}

static int lp_lift(IrCodeCopy *code, IrBlock *b, uint64_t pc) {
    GuestImage *img = (GuestImage *)code->ctx;
    ir_block_reset(b, pc);
    b->ranges[0].pc = pc;
    b->ranges[0].len = 4;
    b->nranges = 1;
    b->len = 4;
    if (pc == 0x1000u) {
        ir_begin_insn(b, pc);
        IrValue r0 = ir_bin(b, IR_ADD, ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, r[0])), ir_const(b, IR_I64, 1));
        ir_put(b, (uint32_t)offsetof(LoopPinState, r[0]), r0);
        IrValue v0 = ir_vec(b, IR_VADD, 2, ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[0])),
                            ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[1])));
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[0]), v0);
        IrValue v4 = ir_bin(b, IR_XOR, ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[4])),
                            ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[7])));
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[4]), v4);
        // Low-64 & high-64 scalar reads of pinned vector slots:
        IrValue lo0 = ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, v[0]));
        IrValue hi4 = ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, v[4]) + 8u);
        IrValue r1 = ir_bin(b, IR_XOR, ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, r[1])),
                            ir_bin(b, IR_ADD, lo0, hi4));
        ir_put(b, (uint32_t)offsetof(LoopPinState, r[1]), r1);
        // Unaligned cross-lane 8-byte partial write into v[2]+4 AND low-32 write into v[6] preserving upper 96 bits:
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[2]) + 4u, r1);
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[6]), ir_conv(b, IR_TRUNC, IR_I32, r0));
        IrValue cond = ir_cmp(b, IR_LTU, r0, ir_const(b, IR_I64, 35));
        ir_term_branch(b, cond, 0x1000u, 0x2000u);
    } else if (pc == 0x2000u) {
        ir_begin_insn(b, pc);
        IrValue cr = ir_call(b, &lp_clobber_helper_def, IR_I64,
                             ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, r[0])),
                             ir_const(b, IR_I64, 0), ir_const(b, IR_I64, 0));
        IrValue hi6 = ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, v[6]) + 8u);
        IrValue v7 = ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[7]));
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[8]), v7);
        ir_put(b, (uint32_t)offsetof(LoopPinState, r[2]), ir_bin(b, IR_XOR, cr, hi6));
        ir_term_syscall(b, 0x3000u);
    } else if (pc == 0x4000u) {
        // Self-looping block with cold IR_PUT on pinned v[5] and mid-block faulting IR_LOAD on iter 5:
        ir_begin_insn(b, 0x4000u);
        IrValue r0 = ir_bin(b, IR_ADD, ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, r[0])), ir_const(b, IR_I64, 1));
        ir_put(b, (uint32_t)offsetof(LoopPinState, r[0]), r0);
        IrValue v3 = ir_vec(b, IR_VADD, 2, ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[3])),
                            ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[1])));
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[3]), v3);
        IrValue cold_v5 = ir_bin(b, IR_XOR, v3, ir_get(b, IR_V128, (uint32_t)offsetof(LoopPinState, v[0])));
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[5]), cold_v5);

        ir_begin_insn(b, 0x4004u);
        IrValue is5 = ir_cmp(b, IR_EQ, r0, ir_const(b, IR_I64, 5));
        IrValue addr = ir_select(b, is5, ir_const(b, IR_I64, 0xdead0000ULL), ir_const(b, IR_I64, 0x100ULL));
        IrValue ld = ir_load(b, IR_I64, addr, 0);
        ir_put(b, (uint32_t)offsetof(LoopPinState, v[5]), ir_vec(b, IR_VSPLAT, 3, ld, IR_NONE));
        ir_term_jump(b, 0x4000u);
    } else if (pc == 0x5000u) {
        // Self-modifying self-loop at writable 0x5000:
        ir_begin_insn(b, 0x5000u);
        if (img->mem[0x5000u] == 0x01u) {
            IrValue r0 = ir_bin(b, IR_ADD, ir_get(b, IR_I64, (uint32_t)offsetof(LoopPinState, r[0])), ir_const(b, IR_I64, 1));
            ir_put(b, (uint32_t)offsetof(LoopPinState, r[0]), r0);
            IrValue is3 = ir_cmp(b, IR_EQ, r0, ir_const(b, IR_I64, 3));
            IrValue nb = ir_select(b, is3, ir_const(b, IR_I8, 0x02u), ir_const(b, IR_I8, 0x01u));
            ir_store(b, ir_const(b, IR_I64, 0x5000u), nb, 0);
            ir_term_jump(b, 0x5000u);
        } else {
            ir_put(b, (uint32_t)offsetof(LoopPinState, r[3]), ir_const(b, IR_I64, 0x77777777ULL));
            ir_term_syscall(b, 0x5004u);
        }
    } else {
        return -1;
    }
    ir_optimize(b);
    return 0;
}

static void lp_init_state(LoopPinState *s, uint64_t start_pc) {
    memset(s, 0, sizeof(*s));
    s->pc = start_pc;
    for (unsigned i = 0; i < 8; ++i) s->r[i] = (i == 0) ? 0 : (UINT64_C(0x1020304050607080) + i * 0x1111ULL);
    for (unsigned k = 0; k < 10; ++k) {
        for (unsigned j = 0; j < 16; ++j) s->v[k][j] = (uint8_t)(k * 17u + j * 13u + 5u);
    }
}

static int test_self_loop_and_vpins(void) {
    GuestImage img;
    memset(&img, 0, sizeof(img));
    img.size = 65536;
    img.mem = (uint8_t *)calloc(1, img.size);
    if (!img.mem) return -1;
    uint64_t mval = UINT64_C(0xfeedface12345678);
    memcpy(img.mem + 0x100u, &mval, 8);
    img.mem[0x5000u] = 0x01u;

    uint8_t *arena = alloc_exec(262144);
    if (!arena) { free(img.mem); return -2; }
    IrJitExecOps eops = {.ctx = NULL, .begin_write = host_begin_write, .end_write = host_end_write};
    _Atomic uint64_t gen = 1;
    IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = mem_read, .write = mem_write};
    IrCacheHost host = {.ctx = &img, .guest = &lp_guest, .read_code = lp_read_code, .lift = lp_lift,
                        .generation = &gen, .writable = lp_writable, .owner = 77};
    IrJit jit;
    if (ir_jit_init(&jit, host_ir_emit, arena, 262144, &eops, 10) != 0) { munmap(arena, 262144); free(img.mem); return -3; }
    ir_jit_enable_fast(&jit, NULL, NULL);

    // Compute ground-truth reference via IrInterp for 0x1000 -> 0x2000:
    LoopPinState ref_st, jit_st;
    lp_init_state(&ref_st, 0x1000u);
    jit_st = ref_st;
    IrInterp inp; ir_interp_init(&inp);
    IrBlock rb; ir_block_init(&rb, &lp_guest);
    for (;;) {
        if (lift_image(lp_lift, &img, &rb, ref_st.pc) != 0) return -4;
        IrExit rex = {0};
        if (ir_interp_run(&inp, &rb, &ref_st, &mem, &rex) != 0) return -5;
        if (rex.kind == IR_EXIT_SYSCALL) break;
    }

    // Pass 1: verify exact budget=0 (max_blocks=1) and budget=6 (max_blocks=7) accounting on native self-loop:
    IrExit jex = {0};
    uint64_t ran = 0;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 1, &ran, &jex) != 0 || ran != 1 || jit_st.r[0] != 1) return -6;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 7, &ran, &jex) != 0 || ran != 7 || jit_st.r[0] != 8) return -7;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 1, &ran, &jex) != 0 || ran != 1 || jit_st.r[0] != 9) return -8;
    while (jex.kind != IR_EXIT_SYSCALL) {
        if (ir_jit_run(&jit, &host, &jit_st, &mem, 64, &ran, &jex) != 0) return -9;
    }
    if (memcmp(&ref_st, &jit_st, sizeof(LoopPinState)) != 0) return -10;

    // Pass 2: with BOTH 0x1000 and 0x2000 already in chain[], one ir_jit_run(max_blocks=100) must execute
    // all 35 self-loop iterations AND chain directly into 0x2000 in a single JIT entry (exact ran == 36)!
    lp_init_state(&jit_st, 0x1000u);
    jex = (IrExit){0}; ran = 0;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 100, &ran, &jex) != 0 ||
        jex.kind != IR_EXIT_SYSCALL || ran != 36 ||
        memcmp(&ref_st, &jit_st, sizeof(LoopPinState)) != 0) {
        fprintf(stderr, "Pass 2 direct chain from self-loop failed: kind=%u ran=%llu\n",
                jex.kind, (unsigned long long)ran);
        return -11;
    }

    // Part B: Mid-loop IR_LOAD fault + cold IR_PUT recovery on pinned v[5] + exact blocks_ran on fault!
    lp_init_state(&ref_st, 0x4000u);
    jit_st = ref_st;
    IrExit ref_fex = {0};
    for (;;) {
        if (lift_image(lp_lift, &img, &rb, ref_st.pc) != 0) return -12;
        if (ir_interp_run(&inp, &rb, &ref_st, &mem, &ref_fex) != 0) return -13;
        if (ref_fex.kind == IR_EXIT_FAULT) break;
    }
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 1, &ran, &jex) != 0 || ran != 1 || jit_st.r[0] != 1) return -14;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 32, &ran, &jex) != 0 ||
        jex.kind != IR_EXIT_FAULT || jex.info != 0xdead0000ULL || jex.pc != 0x4004u ||
        ran != 4 || memcmp(&ref_st, &jit_st, sizeof(LoopPinState)) != 0) {
        fprintf(stderr, "Part B mid-loop fault mismatch: kind=%u ran=%llu pc=0x%llx info=0x%llx\n",
                jex.kind, (unsigned long long)ran, (unsigned long long)jex.pc, (unsigned long long)jex.info);
        return -15;
    }

    // Part C: Writable self-modifying self-loop (SMC at 0x5000 must NOT latch stale native code!):
    lp_init_state(&jit_st, 0x5000u);
    jex = (IrExit){0}; ran = 0;
    if (ir_jit_run(&jit, &host, &jit_st, &mem, 32, &ran, &jex) != 0 ||
        jex.kind != IR_EXIT_SYSCALL || ran != 4 || jit_st.r[0] != 3 || jit_st.r[3] != 0x77777777ULL) {
        fprintf(stderr, "Part C writable SMC self-loop failed: kind=%u ran=%llu r0=%llu r3=0x%llx\n",
                jex.kind, (unsigned long long)ran, (unsigned long long)jit_st.r[0], (unsigned long long)jit_st.r[3]);
        return -16;
    }

    ir_block_destroy(&rb);
    ir_interp_destroy(&inp);
    ir_jit_destroy(&jit);
    munmap(arena, 262144);
    free(img.mem);
    return 0;
}

typedef struct {
    uint8_t *mem;
    size_t size;
    uint64_t ro_start;
    uint64_t ro_end;
    uint64_t ext_start;
    uint64_t ext_end;
    int ext_writable;
    int is_stk;
} EnvMemCtx;

static int env_mem_read(void *ctx, uint64_t addr, void *out, size_t sz) {
    EnvMemCtx *c = (EnvMemCtx *)ctx;
    if (addr > c->size || sz > c->size - addr) return IR_FAULT_MAPERR;
    memcpy(out, c->mem + addr, sz);
    return 0;
}

static int env_mem_write(void *ctx, uint64_t addr, const void *in, size_t sz) {
    EnvMemCtx *c = (EnvMemCtx *)ctx;
    if (addr > c->size || sz > c->size - addr) return IR_FAULT_MAPERR;
    if ((addr < c->ro_end && addr + sz > c->ro_start) || !c->ext_writable) return IR_FAULT_ACCERR;
    memcpy(c->mem + addr, in, sz);
    return 0;
}

static void *env_page_host(void *ctx, uint64_t paddr, int write, int *cow) {
    EnvMemCtx *c = (EnvMemCtx *)ctx;
    if (cow) *cow = 0;
    if (paddr >= c->size || 4096u > c->size - paddr) return NULL;
    if (write && ((paddr < c->ro_end && paddr + 4096u > c->ro_start) || !c->ext_writable)) return NULL;
    return c->mem + paddr;
}

static int env_extent_host(void *ctx, uint64_t addr, IrJitExtent *out, int *is_stk) {
    EnvMemCtx *c = (EnvMemCtx *)ctx;
    if (!c->ext_writable || addr < c->ext_start || addr >= c->ext_end) return 0;
    uint64_t span = c->ext_end - c->ext_start;
    if (span < 4096u) return 0;
    out->base = c->ext_start;
    out->limit256 = span - IR_JIT_ENV_MAX_SPAN;
    out->delta = (uintptr_t)(c->mem + c->ext_start) - (uintptr_t)c->ext_start;
    out->end = c->ext_end;
    *is_stk = c->is_stk;
    return 1;
}

static int test_envelope_and_superpages(void) {
    typedef struct {
        uint64_t r[4];
        uint64_t sp;
        uint64_t pc;
        uint64_t pad[2];
        _Alignas(16) uint8_t v[2][16];
    } EnvState;
    static const IrGuest env_guest = {
        .state_size = sizeof(EnvState),
        .pc_offset = offsetof(EnvState, pc),
        .stack_offsets = {offsetof(EnvState, sp), 0},
        .stack_offset_count = 1,
    };

    const size_t mem_sz = 65536u;
    uint8_t *jmem = (uint8_t *)calloc(1, mem_sz);
    uint8_t *rmem = (uint8_t *)calloc(1, mem_sz);
    uint8_t *code = alloc_exec(65536u);
    IrJitFastCtx *fctx = (IrJitFastCtx *)calloc(1, sizeof(*fctx));
    uint64_t *vals = (uint64_t *)calloc(256u, sizeof(uint64_t));
    if (!jmem || !rmem || !code || !fctx || !vals) return -1;
    if (ir_jit_links_alloc(fctx) != 0) return -1; // the blocks run with a budget: their exits read their link slots
    for (size_t k = 0; k < mem_sz; ++k) {
        jmem[k] = (uint8_t)(k * 131u + 17u);
        rmem[k] = jmem[k];
    }

    EnvMemCtx jctx = {.mem = jmem, .size = mem_sz, .ro_start = 0x1000, .ro_end = 0x2000,
                      .ext_start = 0x2000, .ext_end = 0x10000, .ext_writable = 1, .is_stk = 0};
    EnvMemCtx rctx = jctx;
    rctx.mem = rmem;
    IrMemory im_j = {.ctx = &jctx, .read = env_mem_read, .write = env_mem_write};
    IrMemory im_r = {.ctx = &rctx, .read = env_mem_read, .write = env_mem_write};
    fctx->page_ctx = &jctx;
    fctx->page_host = env_page_host;
    fctx->extent_host = env_extent_host;

    IrInterp inp;
    ir_interp_init(&inp);

    // Part A: Cross-4K unaligned superpage envelope (V128 + scalar 8/4/2/1B straddling 0x4000)
    {
        IrBlock blk;
        ir_block_init(&blk, &env_guest);
        blk.pc = 0x1000;
        ir_begin_insn(&blk, 0x1000);
        IrValue base = ir_get(&blk, IR_I64, offsetof(EnvState, r[0]));
        IrValue v0 = ir_get(&blk, IR_V128, offsetof(EnvState, v[0]));
        IrValue v1 = ir_get(&blk, IR_V128, offsetof(EnvState, v[1]));
        IrValue a16 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 16));
        IrValue a12 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 12));
        IrValue a7  = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 7));
        IrValue a11 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 11));
        IrValue a15 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 15));
        IrValue a17 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 17));
        ir_store(&blk, base, v0, 0);
        ir_store(&blk, a16, v1, 0);
        ir_store(&blk, a12, ir_const(&blk, IR_I64, UINT64_C(0x1122334455667788)), 0);
        IrValue lv = ir_load(&blk, IR_V128, a7, 0);
        IrValue l8 = ir_load(&blk, IR_I64, a11, 0);
        IrValue l4 = ir_load(&blk, IR_I32, a15, 0);
        IrValue l2 = ir_load(&blk, IR_I16, a17, 0);
        ir_put(&blk, offsetof(EnvState, v[0]), lv);
        ir_put(&blk, offsetof(EnvState, r[1]), l8);
        ir_put(&blk, offsetof(EnvState, r[2]), ir_conv(&blk, IR_ZEXT, IR_I64, l4));
        ir_put(&blk, offsetof(EnvState, r[3]), ir_conv(&blk, IR_ZEXT, IR_I64, l2));
        ir_term_jump(&blk, 0x1020);
        ir_optimize(&blk);

        size_t emitted = 0;
        host_begin_write(code, 65536u, NULL);
        int rc = host_ir_emit(&blk, code, 65536u, &emitted);
        host_end_write(code, rc == 0 ? emitted : 0, NULL);
        if (rc != 0) return -2;

        ir_jit_tlb_flush(fctx);
        ir_jit_chain_flush(fctx);
        for (int iter = 0; iter < 2; ++iter) {
            EnvState st_r = {.r = {0x3ff0, 0, 0, 0}, .sp = 0x6008, .pc = 0x1000};
            for (int k = 0; k < 16; ++k) {
                st_r.v[0][k] = (uint8_t)(0x10 + k + iter);
                st_r.v[1][k] = (uint8_t)(0x80 + k + iter);
            }
            EnvState st_j = st_r;
            IrExit rex = {0}, jex = {0};
            if (ir_interp_run(&inp, &blk, &st_r, &im_r, &rex) != 0) return -3;
            fctx->budget = 1;
            fctx->exit = &jex;
            fctx->values = vals;
            ((IrJitBlockFn)(uintptr_t)code)(&st_j, &im_j, &jex, vals, fctx);
            if (memcmp(&st_r, &st_j, sizeof(EnvState)) != 0 ||
                memcmp(rmem + 0x3fe0, jmem + 0x3fe0, 64) != 0 ||
                rex.kind != jex.kind) {
                fprintf(stderr, "Env Part A cross-4K superpage mismatch at iter=%d\n", iter);
                return -4;
            }
            // After iter 0 miss, rw_ext MUST be populated for [0x2000, 0x10000)!
            if (fctx->rw_ext.base != 0x2000 || fctx->rw_ext.limit256 != (0xe000u - IR_JIT_ENV_MAX_SPAN)) {
                fprintf(stderr, "Env Part A rw_ext not populated: base=0x%llx lim=0x%llx\n",
                        (unsigned long long)fctx->rw_ext.base, (unsigned long long)fctx->rw_ext.limit256);
                return -5;
            }
        }

        // Part D: Mid-run ir_jit_tlb_flush MUST invalidate rw_ext immediately when permissions drop!
        ir_jit_tlb_flush(fctx);
        jctx.ext_writable = 0;
        EnvState st_inv = {.r = {0x3ff0, 0, 0, 0}, .sp = 0x6008, .pc = 0x1000};
        IrExit jex_inv = {0};
        fctx->budget = 1;
        fctx->exit = &jex_inv;
        fctx->values = vals;
        ((IrJitBlockFn)(uintptr_t)code)(&st_inv, &im_j, &jex_inv, vals, fctx);
        if (jex_inv.kind != IR_EXIT_FAULT || jex_inv.fault != IR_FAULT_ACCERR || jex_inv.write != 1 ||
            jex_inv.info != 0x3ff0) {
            fprintf(stderr, "Env Part D flush invalidation failed: kind=%u fault=%u w=%u info=0x%llx\n",
                    jex_inv.kind, jex_inv.fault, jex_inv.write, (unsigned long long)jex_inv.info);
            return -6;
        }
        jctx.ext_writable = 1;
        ir_block_destroy(&blk);
    }

    // Part B: Guard page fault (0xfff8 valid + 0x10000 unmapped) & LOAD-then-STORE on RO page (0x1000)
    {
        IrBlock blk;
        ir_block_init(&blk, &env_guest);
        blk.pc = 0x2000;
        ir_begin_insn(&blk, 0x2000);
        IrValue base = ir_get(&blk, IR_I64, offsetof(EnvState, r[0]));
        IrValue l0 = ir_load(&blk, IR_I64, base, 0);
        ir_put(&blk, offsetof(EnvState, r[1]), ir_bin(&blk, IR_XOR, l0, ir_const(&blk, IR_I64, 0x5a5a)));
        ir_begin_insn(&blk, 0x2008);
        IrValue a8 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 8));
        IrValue l1 = ir_load(&blk, IR_I64, a8, 0);
        ir_put(&blk, offsetof(EnvState, r[2]), l1);
        ir_term_jump(&blk, 0x2010);
        ir_optimize(&blk);

        size_t emitted = 0;
        host_begin_write(code, 65536u, NULL);
        int rc = host_ir_emit(&blk, code, 65536u, &emitted);
        host_end_write(code, rc == 0 ? emitted : 0, NULL);
        if (rc != 0) return -7;

        EnvState st_r = {.r = {0xfff8, 0, 0, 0}, .pc = 0x2000};
        EnvState st_j = st_r;
        IrExit rex = {0}, jex = {0};
        if (ir_interp_run(&inp, &blk, &st_r, &im_r, &rex) != 0) return -8;
        fctx->budget = 1;
        fctx->exit = &jex;
        fctx->values = vals;
        ((IrJitBlockFn)(uintptr_t)code)(&st_j, &im_j, &jex, vals, fctx);
        if (jex.kind != IR_EXIT_FAULT || jex.fault != IR_FAULT_MAPERR || jex.info != 0x10000 ||
            jex.pc != 0x2008 || memcmp(&st_r, &st_j, sizeof(EnvState)) != 0) {
            fprintf(stderr, "Env Part B1 guard fault mismatch: kind=%u info=0x%llx pc=0x%llx r1=0x%llx/0x%llx\n",
                    jex.kind, (unsigned long long)jex.info, (unsigned long long)jex.pc,
                    (unsigned long long)st_r.r[1], (unsigned long long)st_j.r[1]);
            return -9;
        }
        ir_block_destroy(&blk);

        // Part B2: LOAD [base+0] then STORE [base+8] on RO page [0x1000, 0x2000)
        ir_block_init(&blk, &env_guest);
        blk.pc = 0x2100;
        ir_begin_insn(&blk, 0x2100);
        base = ir_get(&blk, IR_I64, offsetof(EnvState, r[0]));
        l0 = ir_load(&blk, IR_I64, base, 0);
        ir_put(&blk, offsetof(EnvState, r[1]), l0);
        ir_begin_insn(&blk, 0x2108);
        a8 = ir_bin(&blk, IR_ADD, base, ir_const(&blk, IR_I64, 8));
        ir_store(&blk, a8, l0, 0);
        ir_term_jump(&blk, 0x2110);
        ir_optimize(&blk);

        host_begin_write(code, 65536u, NULL);
        rc = host_ir_emit(&blk, code, 65536u, &emitted);
        host_end_write(code, rc == 0 ? emitted : 0, NULL);
        if (rc != 0) return -10;

        st_r = (EnvState){.r = {0x1000, 0, 0, 0}, .pc = 0x2100};
        st_j = st_r;
        memset(&rex, 0, sizeof(rex));
        memset(&jex, 0, sizeof(jex));
        if (ir_interp_run(&inp, &blk, &st_r, &im_r, &rex) != 0) return -11;
        fctx->budget = 1;
        fctx->exit = &jex;
        fctx->values = vals;
        ((IrJitBlockFn)(uintptr_t)code)(&st_j, &im_j, &jex, vals, fctx);
        if (jex.kind != IR_EXIT_FAULT || jex.fault != IR_FAULT_ACCERR || jex.write != 1 ||
            jex.info != 0x1008 || jex.pc != 0x2108 || memcmp(&st_r, &st_j, sizeof(EnvState)) != 0) {
            fprintf(stderr, "Env Part B2 RO load-then-store mismatch: kind=%u fault=%u w=%u info=0x%llx\n",
                    jex.kind, jex.fault, jex.write, (unsigned long long)jex.info);
            return -12;
        }
        ir_block_destroy(&blk);
    }

    // Part C: Chained SUB push/pop stack lane (`stk_ext`) + 0xfffffffffffffff8 wraparound
    {
        IrBlock blk;
        ir_block_init(&blk, &env_guest);
        blk.pc = 0x2200;
        ir_begin_insn(&blk, 0x2200);
        IrValue s0 = ir_get(&blk, IR_I64, offsetof(EnvState, sp));
        IrValue s1 = ir_bin(&blk, IR_SUB, s0, ir_const(&blk, IR_I64, 8));
        ir_store(&blk, s1, ir_const(&blk, IR_I64, UINT64_C(0xaaaaaaaaaaaaaaaa)), 0);
        ir_begin_insn(&blk, 0x2204);
        IrValue s2 = ir_bin(&blk, IR_SUB, s1, ir_const(&blk, IR_I64, 8));
        ir_store(&blk, s2, ir_const(&blk, IR_I64, UINT64_C(0xbbbbbbbbbbbbbbbb)), 0);
        ir_begin_insn(&blk, 0x2208);
        IrValue s3 = ir_bin(&blk, IR_SUB, s2, ir_const(&blk, IR_I64, 8));
        ir_store(&blk, s3, ir_const(&blk, IR_I64, UINT64_C(0xcccccccccccccccc)), 0);
        ir_put(&blk, offsetof(EnvState, sp), s3);
        ir_term_jump(&blk, 0x2210);
        ir_optimize(&blk);

        size_t emitted = 0;
        host_begin_write(code, 65536u, NULL);
        int rc = host_ir_emit(&blk, code, 65536u, &emitted);
        host_end_write(code, rc == 0 ? emitted : 0, NULL);
        if (rc != 0) return -13;

        ir_jit_tlb_flush(fctx);
        jctx.is_stk = 1;
        for (int iter = 0; iter < 2; ++iter) {
            EnvState st_r = {.sp = 0x6008, .pc = 0x2200};
            EnvState st_j = st_r;
            IrExit rex = {0}, jex = {0};
            if (ir_interp_run(&inp, &blk, &st_r, &im_r, &rex) != 0) return -14;
            fctx->budget = 1;
            fctx->exit = &jex;
            fctx->values = vals;
            ((IrJitBlockFn)(uintptr_t)code)(&st_j, &im_j, &jex, vals, fctx);
            if (memcmp(&st_r, &st_j, sizeof(EnvState)) != 0 ||
                memcmp(rmem + 0x5fe0, jmem + 0x5fe0, 48) != 0 ||
                fctx->stk_ext.base != 0x2000) {
                fprintf(stderr, "Env Part C stk_ext chained SUB mismatch at iter=%d\n", iter);
                return -15;
            }
        }

        // Wraparound at sp = 0 -> s1 = 0xfffffffffffffff8 must fault cleanly without touching host memory!
        EnvState st_wrap = {.sp = 0, .pc = 0x2200};
        IrExit jex_wrap = {0};
        fctx->budget = 1;
        fctx->exit = &jex_wrap;
        fctx->values = vals;
        ((IrJitBlockFn)(uintptr_t)code)(&st_wrap, &im_j, &jex_wrap, vals, fctx);
        if (jex_wrap.kind != IR_EXIT_FAULT || jex_wrap.fault != IR_FAULT_MAPERR ||
            jex_wrap.write != 1 || jex_wrap.info != UINT64_C(0xfffffffffffffff8)) {
            fprintf(stderr, "Env Part C wraparound fault mismatch: kind=%u info=0x%llx\n",
                    jex_wrap.kind, (unsigned long long)jex_wrap.info);
            return -16;
        }
        ir_block_destroy(&blk);
    }

    ir_interp_destroy(&inp);
    free(vals);
    ir_jit_links_free(fctx);
    free(fctx);
    munmap(code, 65536u);
    free(rmem);
    free(jmem);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *elf_o0 = argv[1];
    const char *elf_o2 = argv[2];
    const char *label = argv[3];

    // 1. SMC + Exact IR_EXIT_FAULT parity + Native Self-Loop Latch & 8-slot VPin + Envelope/Superpage torture
    int smc_rc = test_smc_and_fault();
    if (smc_rc != 0) { fprintf(stderr, "%s: SMC/fault test failed (%d)\n", label, smc_rc); return 1; }
    int lp_rc = test_self_loop_and_vpins();
    if (lp_rc != 0) { fprintf(stderr, "%s: self-loop/vpin torture failed (%d)\n", label, lp_rc); return 1; }
    int env_rc = test_envelope_and_superpages();
    if (env_rc != 0) { fprintf(stderr, "%s: envelope/superpage torture failed (%d)\n", label, env_rc); return 1; }

    // 2. Lockstep per-block differential oracle on BOTH -O0 and -O2 ELFs!
    uint64_t b0 = 0, b2 = 0;
    char msg0[1024] = {0}, msg2[1024] = {0};
    IrJitStats st0 = {0}, st2 = {0};
    double t0 = now_ms();
    int r0 = run_lockstep(elf_o0, &b0, msg0, &st0);
    if (r0 != 0) { fprintf(stderr, "%s (-O0): lockstep failed (%d)\n", label, r0); return 2; }
    int r2 = run_lockstep(elf_o2, &b2, msg2, &st2);
    if (r2 != 0) { fprintf(stderr, "%s (-O2): lockstep failed (%d)\n", label, r2); return 3; }
    if (strcmp(msg0, msg2) != 0) {
        fprintf(stderr, "%s: -O0 vs -O2 hash mismatch: %s vs %s\n", label, msg0, msg2);
        return 4;
    }

    // 3. Tiny 8 KiB arena flush stress test + cross-process IrJitShare adoption & DT_TEXTREL rejection
    uint64_t flushes = 0;
    if (run_arena_flush_stress(elf_o2, msg2, &flushes) != 0) {
        fprintf(stderr, "%s: 8 KiB arena flush stress failed\n", label);
        return 5;
    }
    int share_rc = test_ir_jit_share(elf_o2, msg2);
    if (share_rc != 0) {
        fprintf(stderr, "%s: IrJitShare cross-process cache test failed (%d)\n", label, share_rc);
        return 6;
    }
    int space_rc = test_ir_jit_space(elf_o2, msg2);
    if (space_rc != 0) {
        fprintf(stderr, "%s: IrJitSpace address-space test failed (%d)\n", label, space_rc);
        return 6;
    }

    // 4. 500-block randomized IR differential fuzzer (all i8/i16/i32/i64 ops + boundary operands)
    {
        static const uint64_t edges[] = {
            0, 1, 2, 7, 8, 15, 16, 31, 32, 63, 64, 0x7f, 0x80, 0xff,
            0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000u, 0xffffffffu,
            UINT64_C(0x100000000), UINT64_C(0x7fffffffffffffff),
            UINT64_C(0x8000000000000000), UINT64_C(0xffffffffffffffff),
        };
        static const IrType tys[4] = {IR_I8, IR_I16, IR_I32, IR_I64};
        static const IrOpcode binops[] = {
            IR_ADD, IR_SUB, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_ANDN,
            IR_SHL, IR_SHR, IR_SAR, IR_ROL, IR_ROR, IR_UDIV, IR_UREM, IR_SDIV, IR_SREM,
        };
        static const IrOpcode unops[] = {IR_NOT, IR_NEG, IR_CLZ, IR_CTZ, IR_POPCNT};
        static const IrOpcode cmpops[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};
        typedef struct { uint64_t pc; uint64_t r[16]; uint8_t scratch[64]; } FuzzState;
        static const IrGuest fguest = {
            .name = "fuzz", .state_size = sizeof(FuzzState),
            .pc_offset = (uint32_t)offsetof(FuzzState, pc),
            .scratch_offset = (uint32_t)offsetof(FuzzState, scratch),
            .scratch_size = 64,
            .pinned_offsets = {
                (uint16_t)offsetof(FuzzState, r[0]),
                (uint16_t)offsetof(FuzzState, r[1]),
                (uint16_t)offsetof(FuzzState, r[2]),
                (uint16_t)offsetof(FuzzState, r[3]),
            },
            .pinned_count = 4,
        };
        uint64_t rng = UINT64_C(0x123456789abcdef1);
        uint8_t *fcode = alloc_exec(262144);
        if (!fcode) return 6;
        uint8_t rmem[4096], jmem[4096];
        IrJitFastCtx *fctx = (IrJitFastCtx *)calloc(1, sizeof(*fctx));
        if (!fctx) { munmap(fcode, 262144); return 6; }
        IrInterp finp; ir_interp_init(&finp);
        IrBlock fb; ir_block_init(&fb, &fguest);
        for (int iter = 0; iter < 500; ++iter) {
            ir_block_reset(&fb, 0x1000);
            FuzzState rst = {0}, jst = {0};
            rst.pc = 0x1000;
            for (int k = 0; k < 16; ++k) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                rst.r[k] = (rng & 3u) ? edges[rng % (sizeof(edges) / sizeof(edges[0]))] : rng;
            }
            for (int k = 0; k < 4096; ++k) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                rmem[k] = (uint8_t)rng;
            }
            jst = rst; memcpy(jmem, rmem, sizeof(rmem));
            uint64_t fpc = 0x1000;
            for (int s = 0; s < 16; ++s) {
                ir_begin_insn(&fb, fpc); fpc += 4;
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                IrType ty = tys[rng & 3u];
                uint32_t idx_a = (uint32_t)((rng >> 4) & 15u);
                uint32_t sub_a = (idx_a < 15u && ((rng >> 29) & 3u) == 0) ? (uint32_t)((rng >> 31) & 7u) : 0u;
                uint32_t ra = (uint32_t)(offsetof(FuzzState, r) + 8u * idx_a + sub_a);
                uint32_t rb = (uint32_t)(offsetof(FuzzState, r) + 8u * ((rng >> 8) & 15u));
                uint32_t rc = (uint32_t)(offsetof(FuzzState, r) + 8u * ((rng >> 12) & 15u));
                IrValue va = ir_get(&fb, ty, ra), vb = ir_get(&fb, ty, rb), vc = ir_get(&fb, ty, rc);
                IrValue res = IR_NONE;
                unsigned kind = (unsigned)((rng >> 16) % 8u);
                if (kind == 0) res = ir_bin(&fb, binops[(rng >> 24) % (sizeof(binops)/sizeof(binops[0]))], va, vb);
                else if (kind == 1) res = ir_un(&fb, unops[(rng >> 24) % (sizeof(unops)/sizeof(unops[0]))], va);
                else if (kind == 2) { res = ir_cmp(&fb, cmpops[(rng >> 24) % (sizeof(cmpops)/sizeof(cmpops[0]))], va, vb); ty = IR_I32; }
                else if (kind == 3) res = ir_select(&fb, ir_get(&fb, IR_I32, rc), va, vb);
                else if (kind == 4) {
                    IrType dst = tys[(rng >> 24) & 3u];
                    if (ir_type_bytes(dst) > ir_type_bytes(ty)) { res = ir_conv(&fb, (rng & (1u << 28)) ? IR_SEXT : IR_ZEXT, dst, va); ty = dst; }
                    else if (ir_type_bytes(dst) < ir_type_bytes(ty)) { res = ir_conv(&fb, IR_TRUNC, dst, va); ty = dst; }
                    else res = ir_bin(&fb, IR_XOR, va, vb);
                } else if (kind == 5) {
                    if (ty == IR_I8) { res = ir_un(&fb, IR_PARITY8, va); ty = IR_I32; }
                    else if (ty == IR_I64 && (rng & (1u << 24))) res = ir_bin(&fb, (rng & (1u << 25)) ? IR_UMULH : IR_SMULH, va, vb);
                    else res = ir_un(&fb, IR_BSWAP, va);
                } else if (kind == 6) {
                    IrValue addr = ir_const(&fb, IR_I64, (rng >> 24) % 3900u);
                    ir_store(&fb, addr, va, 0);
                    ir_begin_insn(&fb, fpc); fpc += 4;
                    res = ir_load(&fb, ty, addr, 0);
                } else res = ir_bin(&fb, IR_ADD, va, vc);
                uint32_t max_sub = (s < 15) ? 8u : (9u - ir_type_bytes(ty));
                uint32_t sub = ((rng >> 20) & 3u) == 0 ? (uint32_t)(((rng >> 22) & 7u) % max_sub) : 0u;
                ir_put(&fb, (uint32_t)(offsetof(FuzzState, r) + 8u * (unsigned)s + sub), res);
            }
            ir_term_jump(&fb, 0x2000);
            IrMemory rir = {.ctx = rmem, .delta = (uintptr_t)rmem, .limit = 4096, .read = mem_read, .write = mem_write};
            IrMemory jir = {.ctx = jmem, .delta = (uintptr_t)jmem, .limit = 4096, .read = mem_read, .write = mem_write};
            IrExit rex = {0}, jex = {0};
            if (ir_interp_run(&finp, &fb, &rst, &rir, &rex) != 0) return 7;
            size_t emitted = 0;
            host_begin_write(fcode, 262144, NULL);
            int erc = host_ir_emit(&fb, fcode, 262144, &emitted);
            host_end_write(fcode, erc == 0 ? emitted : 0, NULL);
            if (erc != 0) return 8;
            uint64_t *vals = (uint64_t *)calloc((size_t)fb.nops * 2u, sizeof(uint64_t));
            ir_jit_tlb_flush(fctx);
            ir_jit_chain_flush(fctx);
            fctx->exit = &jex;
            ((IrJitBlockFn)(uintptr_t)fcode)(&jst, &jir, &jex, vals, fctx);
            free(vals);
            if (memcmp(&rst, &jst, sizeof(rst)) != 0 || memcmp(rmem, jmem, sizeof(rmem)) != 0 ||
                rex.kind != jex.kind || rex.pc != jex.pc) {
                fprintf(stderr, "%s: 500-block IR fuzzer diverged at iter %d\n", label, iter);
                free(fctx);
                return 9;
            }
        }
        free(fctx);
        ir_block_destroy(&fb); ir_interp_destroy(&finp); munmap(fcode, 262144);
    }

#if defined(IRJIT_GUEST_X86_64)
    // 5. x86-64 MXCSR.PE sticky-bit & packed SSE2 (ADDPD/SUBPD/MULPD/DIVPD/SQRTPD/SHUFPD/ADDPS/...) edge-case lockstep
    {
        static const uint8_t sse_code[] = {
            0xf2, 0x0f, 0x58, 0xc1,             // addsd  xmm1, xmm0
            0x66, 0x0f, 0x58, 0xd3,             // addpd  xmm3, xmm2
            0x66, 0x0f, 0x5c, 0xe3,             // subpd  xmm3, xmm4
            0x66, 0x0f, 0x59, 0xeb,             // mulpd  xmm3, xmm5
            0x66, 0x0f, 0x5e, 0xf3,             // divpd  xmm3, xmm6
            0x66, 0x0f, 0x51, 0xfb,             // sqrtpd xmm3, xmm7
            0x66, 0x0f, 0xc6, 0xd3, 0x01,       // shufpd $1, xmm3, xmm2
            0x0f, 0x58, 0xc1,                   // addps  xmm1, xmm0
            0x0f, 0x59, 0xd3,                   // mulps  xmm3, xmm2
            0x0f, 0xc6, 0xd3, 0x93,             // shufps $0x93, xmm3, xmm2
            0xc3,                               // retq
        };
        static const uint64_t lane_cases[][2] = {
            {UINT64_C(0x3ff8000000000000), UINT64_C(0x4002000000000000)}, // exact 1.5, 2.25
            {UINT64_C(0x3ff0000000000000), UINT64_C(0x3fb999999999999a)}, // inexact 1.0, 0.1 (sets PE=1)
            {UINT64_C(0x4008000000000000), UINT64_C(0x8000000000000000)}, // 3.0 and -0.0 (sqrt(-0.0) == -0.0)
            {UINT64_C(0x3ff0000000000000), UINT64_C(0x0008000000000000)}, // lane 1 subnormal -> helper
            {UINT64_C(0x3ff0000000000000), UINT64_C(0x7ff8000000000022)}, // lane 1 qNaN payload -> helper
            {UINT64_C(0x3ff0000000000000), UINT64_C(0x7ff0000000000001)}, // lane 1 sNaN -> helper (IE)
            {UINT64_C(0x1a70000000000000), UINT64_C(0x1a70000000000000)}, // 2^-600 * 2^-600 -> underflow 0 (UE|PE)
            {UINT64_C(0x3ff0000000000000), UINT64_C(0x0000000000000000)}, // lane 1 zero (div by 0 -> ZE)
            {UINT64_C(0x4010000000000000), UINT64_C(0xc010000000000000)}, // lane 1 -4.0 (sqrt(-4) -> IE)
        };
        GuestImage simg;
        memset(&simg, 0, sizeof(simg));
        simg.size = 65536;
        simg.mem = (uint8_t *)calloc(1, simg.size);
        if (!simg.mem) return 10;
        memcpy(simg.mem + 0x1000, sse_code, sizeof(sse_code));
        uint64_t ret_addr = 0x2000;
        memcpy(simg.mem + 0x8000, &ret_addr, 8);

        IrBlock sb;
        ir_block_init(&sb, &x86_ir_guest);
        if (lift_image(guest_lift, &simg, &sb, 0x1000) != 0) { free(simg.mem); return 11; }
        uint8_t *scode = alloc_exec(65536);
        size_t semit = 0;
        host_begin_write(scode, 65536, NULL);
        int serc = host_ir_emit(&sb, scode, 65536, &semit);
        host_end_write(scode, serc == 0 ? semit : 0, NULL);
        if (serc != 0) { free(simg.mem); return 12; }

        IrInterp sinp;
        ir_interp_init(&sinp);
        IrJitFastCtx *sctx = (IrJitFastCtx *)calloc(1, sizeof(*sctx));
        uint64_t *svals = (uint64_t *)calloc((size_t)sb.nops * 2u, sizeof(uint64_t));
        IrMemory smem = {.ctx = &simg, .delta = (uintptr_t)simg.mem, .limit = simg.size, .read = mem_read, .write = mem_write};

        static const uint32_t mx_inits[] = {0x1f80u, 0x1fa0u, 0x7fc0u};
        for (size_t mi = 0; mi < sizeof(mx_inits) / sizeof(mx_inits[0]); ++mi) {
            for (size_t ci = 0; ci < sizeof(lane_cases) / sizeof(lane_cases[0]); ++ci) {
                X86CpuState rst, jst;
                x86_cpu_state_init(&rst, NULL);
                rst.rip = 0x1000;
                rst.gpr[X86_RSP] = 0x8000;
                memcpy(rst.fx + X86_FX_MXCSR, &mx_inits[mi], 4);
                for (unsigned xr = 0; xr < 8; ++xr) {
                    uint64_t lo = lane_cases[(ci + xr) % 9][0];
                    uint64_t hi = lane_cases[(ci + xr) % 9][1];
                    memcpy(rst.fx + X86_FX_XMM + 16u * xr, &lo, 8);
                    memcpy(rst.fx + X86_FX_XMM + 16u * xr + 8u, &hi, 8);
                }
                jst = rst;
                IrExit rex = {0}, jex = {0};
                if (ir_interp_run(&sinp, &sb, &rst, &smem, &rex) != 0) return 13;
                ir_jit_tlb_flush(sctx);
                ir_jit_chain_flush(sctx);
                sctx->exit = &jex;
                sctx->values = svals;
                ((IrJitBlockFn)(uintptr_t)scode)(&jst, &smem, &jex, svals, sctx);
                if (memcmp(rst.fx, jst.fx, sizeof(rst.fx)) != 0 ||
                    memcmp(rst.gpr, jst.gpr, sizeof(rst.gpr)) != 0 ||
                    rst.rip != jst.rip || rex.kind != jex.kind) {
                    uint32_t rmx = 0, jmx = 0;
                    memcpy(&rmx, rst.fx + X86_FX_MXCSR, 4);
                    memcpy(&jmx, jst.fx + X86_FX_MXCSR, 4);
                    fprintf(stderr, "SSE2 packed/PE lockstep mismatch at mx=0x%x case=%zu: ref_mx=0x%x jit_mx=0x%x\n",
                            mx_inits[mi], ci, rmx, jmx);
                    return 14;
                }
            }
        }
        free(svals); free(sctx); ir_interp_destroy(&sinp); munmap(scode, 65536); ir_block_destroy(&sb); free(simg.mem);
    }

    // 6. Fresh-MXCSR FMA3 (vfmadd213ps, vfmadd132pd, vfmaddsub231ps, vfnmadd213ss) cancellation-underflow & NaN-order lockstep:
    {
        static const uint8_t fma_code[] = {
            0xc4, 0xe2, 0x71, 0xa8, 0xc2, // vfmadd213ps  xmm2, xmm1, xmm0
            0xc4, 0xe2, 0xd9, 0x98, 0xdd, // vfmadd132pd  xmm5, xmm4, xmm3
            0xc4, 0xe2, 0x71, 0xb6, 0xf2, // vfmaddsub231ps xmm2, xmm1, xmm6
            0xc4, 0xe2, 0x71, 0xad, 0xfa, // vfnmadd213ss xmm2, xmm1, xmm7
            0xc3,                         // retq
        };
        static const uint32_t f32_triples[][3] = {
            {0x3fc00000u, 0x40000000u, 0x3f000000u}, // exact 1.5 * 2.0 + 0.5
            {0x3f800001u, 0x3f800001u, 0xbfe00001u}, // fused rounding diff (inexact -> PE)
            {0x3f800001u, 0x00fffffeu, 0x81000000u}, // ALL NORMAL -> cancellation underflow -2^-171 -> -0.0f (UE|PE)!
            {0x00000000u, 0x40400000u, 0x00000000u}, // 0 * 3 + 0 -> +0.0f (fast path, NO UE!)
            {0x80000000u, 0x3f800000u, 0x80000000u}, // -0.0 * 1.0 + (-0.0) -> -0.0f
            {0x00400001u, 0x40000000u, 0x3f800000u}, // subnormal input -> helper
            {0x7fc00111u, 0x7fc00222u, 0x7fc00333u}, // 3 distinct qNaN payloads -> operand-order priority
            {0x7f800001u, 0x3f800000u, 0x3f800000u}, // sNaN -> IE
            {0x00000000u, 0x7f800000u, 0x3f800000u}, // 0 * Inf + 1 -> IE
        };
        GuestImage fimg;
        memset(&fimg, 0, sizeof(fimg));
        fimg.size = 65536;
        fimg.mem = (uint8_t *)calloc(1, fimg.size);
        if (!fimg.mem) return 15;
        memcpy(fimg.mem + 0x1000, fma_code, sizeof(fma_code));
        uint64_t ret_addr = 0x2000;
        memcpy(fimg.mem + 0x8000, &ret_addr, 8);

        IrBlock fb;
        ir_block_init(&fb, &x86_ir_guest);
        if (lift_image(guest_lift, &fimg, &fb, 0x1000) != 0) { free(fimg.mem); return 16; }
        uint8_t *fcode = alloc_exec(65536);
        size_t femit = 0;
        host_begin_write(fcode, 65536, NULL);
        int ferc = host_ir_emit(&fb, fcode, 65536, &femit);
        host_end_write(fcode, ferc == 0 ? femit : 0, NULL);
        if (ferc != 0) { free(fimg.mem); return 17; }

        IrInterp finp;
        ir_interp_init(&finp);
        IrJitFastCtx *fctx = (IrJitFastCtx *)calloc(1, sizeof(*fctx));
        uint64_t *fvals = (uint64_t *)calloc((size_t)fb.nops * 2u, sizeof(uint64_t));
        IrMemory fmem = {.ctx = &fimg, .delta = (uintptr_t)fimg.mem, .limit = fimg.size, .read = mem_read, .write = mem_write};

        static const uint32_t fmx_inits[] = {0x1f80u, 0x1fa0u, 0x7fc0u};
        for (size_t mi = 0; mi < 3; ++mi) {
            for (size_t ci = 0; ci < sizeof(f32_triples) / sizeof(f32_triples[0]); ++ci) {
                X86CpuState rst, jst;
                x86_cpu_state_init(&rst, NULL);
                rst.rip = 0x1000;
                rst.gpr[X86_RSP] = 0x8000;
                memcpy(rst.fx + X86_FX_MXCSR, &fmx_inits[mi], 4);
                uint32_t x0[4] = {f32_triples[ci][0], f32_triples[(ci + 1) % 9][0], 0x3fc00000u, 0x40000000u};
                uint32_t x1[4] = {f32_triples[ci][1], f32_triples[(ci + 1) % 9][1], 0x40000000u, 0x00000000u};
                uint32_t x2[4] = {f32_triples[ci][2], f32_triples[(ci + 1) % 9][2], 0x3f000000u, 0x80000000u};
                memcpy(rst.fx + X86_FX_XMM + 16u * 0, x0, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 1, x1, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 2, x2, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 6, x2, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 7, x0, 16);
                uint64_t d3[2] = {UINT64_C(0x3ff0000000000001), UINT64_C(0x4004000000000000)};
                uint64_t d4[2] = {ci == 2 ? UINT64_C(0x8020000000000000) : UINT64_C(0x3fe0000000000000), UINT64_C(0xc024000000000000)};
                uint64_t d5[2] = {ci == 2 ? UINT64_C(0x001ffffffffffffe) : UINT64_C(0x4000000000000000), UINT64_C(0x4010000000000000)};
                memcpy(rst.fx + X86_FX_XMM + 16u * 3, d3, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 4, d4, 16);
                memcpy(rst.fx + X86_FX_XMM + 16u * 5, d5, 16);
                jst = rst;
                IrExit rex = {0}, jex = {0};
                if (ir_interp_run(&finp, &fb, &rst, &fmem, &rex) != 0) return 18;
                ir_jit_tlb_flush(fctx);
                ir_jit_chain_flush(fctx);
                fctx->exit = &jex;
                fctx->values = fvals;
                ((IrJitBlockFn)(uintptr_t)fcode)(&jst, &fmem, &jex, fvals, fctx);
                if (memcmp(rst.fx, jst.fx, sizeof(rst.fx)) != 0 ||
                    memcmp(rst.gpr, jst.gpr, sizeof(rst.gpr)) != 0 ||
                    rst.rip != jst.rip || rex.kind != jex.kind) {
                    uint32_t rmx = 0, jmx = 0;
                    memcpy(&rmx, rst.fx + X86_FX_MXCSR, 4);
                    memcpy(&jmx, jst.fx + X86_FX_MXCSR, 4);
                    fprintf(stderr, "FMA3 fresh-MXCSR lockstep mismatch at mx=0x%x case=%zu: ref_mx=0x%x jit_mx=0x%x\n",
                            fmx_inits[mi], ci, rmx, jmx);
                    return 19;
                }
            }
        }
        free(fvals); free(fctx); ir_interp_destroy(&finp); munmap(fcode, 65536); ir_block_destroy(&fb); free(fimg.mem);
    }
#endif

    double elapsed = now_ms() - t0;

    // ---- ASLR-safe IrJitShare disk persistence & relocation torture (PROT_NONE old-slab trap) ----
    {
        size_t mcap = 2u * 1024u * 1024u, ccap = 2u * 1024u * 1024u;
        uint8_t *mb1 = (uint8_t *)mmap(NULL, mcap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint8_t *cb1 = alloc_exec(ccap);
        uint8_t *mb2 = (uint8_t *)mmap(NULL, mcap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint8_t *cb2 = alloc_exec(ccap);
        uint8_t *pa1 = alloc_exec(262144);
        uint8_t *pa2 = alloc_exec(262144);
        if (mb1 == MAP_FAILED || !cb1 || mb2 == MAP_FAILED || !cb2 || !pa1 || !pa2 || mb1 == mb2 || cb1 == cb2)
            return 20;

        IrJitShareExecOps sops = {.begin_write = host_begin_write, .end_write = host_end_write};
        IrJitExecOps eops = {.begin_write = host_begin_write, .end_write = host_end_write};
        IrJitShare sh1, sh2;
        if (ir_jit_share_init(&sh1, mb1, mcap, cb1, ccap, &sops) != 0) return 21;
        ir_jit_share_set_reloc_emitter(&sh1, host_ir_emit_reloc, 0);

        // Cold run into sh1:
        GuestImage img1;
        if (load_elf(argv[2], &img1) != 0) return 22;
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState st_cold;
        aarch64_cpu_state_init(&st_cold, NULL);
        st_cold.pc = img1.entry; st_cold.sp = GUEST_ARENA_SIZE - 4096u;
        const IrGuest *pguest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState st_cold;
        x86_cpu_state_init(&st_cold, NULL);
        st_cold.rip = img1.entry; st_cold.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
        const IrGuest *pguest = &x86_ir_guest;
#endif
        _Atomic uint64_t pgen1 = 1;
        IrMemory pmem1 = {.ctx = &img1, .delta = (uintptr_t)img1.mem, .limit = img1.size, .read = mem_read, .write = mem_write};
        IrCacheHost phost1 = {.ctx = &img1, .guest = pguest, .read_code = guest_read_code, .lift = guest_lift,
                              .generation = &pgen1, .writable = share_ro_writable, .owner = 10};
        IrJit pjit1;
        if (ir_jit_init(&pjit1, host_ir_emit, pa1, 262144, &eops, 10) != 0) return 23;
        ir_jit_enable_fast(&pjit1, NULL, NULL);
        ir_jit_attach_share(&pjit1, &sh1, share_ro_key, NULL);
        while (!img1.exited) {
            IrExit pex = {0}; uint64_t pran = 0;
            if (ir_jit_run(&pjit1, &phost1, &st_cold, &pmem1, 512, &pran, &pex) != 0) return 24;
            if (pex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img1, &st_cold)) break; }
            else if (pex.kind != IR_EXIT_JUMP) return 25;
        }
        uint64_t pub1 = 0;
        ir_jit_share_stats(&sh1, &pub1, NULL, NULL, NULL);
        if (img1.exit_code != 42 || pub1 < 20) return 26;

        IrJitShareBuildId bid = {.words = {0x101, 0x202, 0x303, 0x404, 0x505}};
        MemStream stream = {0};
        IrJitShareSaved saved1 = {0};
        if (ir_jit_share_save(&sh1, &bid, 0, ms_write, &stream, &saved1) != 0 || stream.len <= 192) return 27;
        if (saved1.bytes != stream.len || saved1.blocks != pub1 || saved1.used != pub1 || saved1.kept ||
            saved1.over || saved1.old) return 127;
        // What a block's record takes in the file, against what it takes in the pool.
        size_t meta1 = 0, code1 = 0;
        ir_jit_share_stats(&sh1, NULL, NULL, &meta1, &code1);
        if (stream.len >= meta1 + code1) return 128;

        // Poison & PROT_NONE the cold slabs so ANY unrelocated pointer into mb1/cb1 crashes immediately!
        ir_jit_destroy(&pjit1);
        mprotect(mb1, mcap, PROT_NONE);
        mprotect(cb1, ccap, PROT_NONE);

        if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
        ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);

        // 1) Wrong build_id must fail cleanly:
        IrJitShareBuildId bad_bid = bid;
        bad_bid.words[3] ^= 1u;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bad_bid, stream.buf, stream.len) == 0) return 29;

        // 2) A file cut short has no tail and is no file, wherever it is cut:
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len - 17u) == 0) return 30;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len - 128u) == 0) return 30;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, 64u) == 0) return 30;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, 0) == 0) return 30;

        // 3) A file of the format before this one (its version is at byte 16), and one whose tail
        //    was changed (the number of its blocks), are not taken:
        stream.buf[16] ^= 1u;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) == 0) return 31;
        stream.buf[16] ^= 1u;
        stream.buf[stream.len - 128u + offsetof(IrJitShareFileTail, count)] ^= 0x40u;
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) == 0) return 31;
        stream.buf[stream.len - 128u + offsetof(IrJitShareFileTail, count)] ^= 0x40u;
        if (ir_jit_share_file_blocks(&sh2) != 0 || ir_jit_share_take_all(&sh2) != 0) return 31;

        // 4) One changed byte in a block (its code, its packed record, its sizes) costs that block
        //    alone: its checksum fails when it is taken, and the others are taken.
        {
            static const size_t in_first_blob[] = {64u + 104u + 40u, 64u + 104u + 3u, 64u + 80u,
                                                   64u + offsetof(IrJitShareBlobHead, check),
                                                   64u + offsetof(IrJitShareKey, pc)};
            for (size_t t = 0; t < sizeof(in_first_blob) / sizeof(in_first_blob[0]); ++t) {
                stream.buf[in_first_blob[t]] ^= 0x04u;
                if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
                ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
                if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 131;
                if (ir_jit_share_take_all(&sh2) != pub1 - 1u) return 132;
                stream.buf[in_first_blob[t]] ^= 0x04u;
            }
        }

        // 5) The file whole: every block of it can be taken (into another pool, at other addresses).
        if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
        ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 32;
        if (ir_jit_share_file_blocks(&sh2) != pub1 || ir_jit_share_take_all(&sh2) != pub1 ||
            ir_jit_share_loaded_count(&sh2) != pub1) return 33;

        // 6) A save over its limit keeps the blocks found most often, wherever they are in the pool,
        //    in a file no larger than the limit. The last fifth of the file's blocks (the last the
        //    cold run came to) are looked up three times each; a save of the pool under half the
        //    file's size keeps every one of them and leaves out earlier ones.
        {
            IrJitShareFile whole;
            IrJitShareFileShape shape = {.host_arch = 0, .entry_bytes = (uint32_t)sizeof(IrJitSharedEntry),
                                         .block_bytes = (uint32_t)sizeof(IrBlock), .op_bytes = (uint32_t)sizeof(IrOp)};
#if defined(__x86_64__)
            shape.host_arch = IR_JIT_SHARE_HOST_X86_64;
#else
            shape.host_arch = IR_JIT_SHARE_HOST_AARCH64;
#endif
            if (ir_jit_share_file_open(&whole, stream.buf, stream.len, &bid, &shape) != 0) return 140;
            uint32_t hot_from = whole.count - whole.count / 5u;
            GuestImage himg;
            if (load_elf(argv[2], &himg) != 0) return 141;
            _Atomic uint64_t hgen = 1;
            IrCacheHost hhost = {.ctx = &himg, .guest = pguest, .read_code = guest_read_code, .lift = guest_lift,
                                 .generation = &hgen, .writable = share_ro_writable, .owner = 30};
            for (uint32_t i = hot_from; i < whole.count; ++i) {
                const IrJitShareBlobHead *bh = ir_jit_share_file_blob(&whole, i, 1);
                if (!bh) return 142;
                for (int k = 0; k < 3; ++k)
                    if (!ir_jit_share_lookup(&sh2, &hhost, &bh->key, bh->key.pc)) return 143;
            }
            MemStream part = {0};
            IrJitShareSaved saved2 = {0};
            uint64_t limit = stream.len / 2u;
            if (ir_jit_share_save(&sh2, &bid, limit, ms_write, &part, &saved2) != 0) return 144;
            if (part.len > limit || saved2.bytes != part.len || saved2.blocks >= pub1 || saved2.over == 0 ||
                saved2.blocks < whole.count / 5u) return 145;
            IrJitShareFile some;
            if (ir_jit_share_file_open(&some, part.buf, part.len, &bid, &shape) != 0) return 146;
            uint32_t early_missing = 0;
            for (uint32_t i = 0; i < whole.count; ++i) {
                const IrJitShareBlobHead *bh = ir_jit_share_file_blob(&whole, i, 1);
                uint32_t at = ir_jit_share_file_find(&some, ir_jit_share_key_hash(&bh->key), &bh->key);
                if (i >= hot_from && at == UINT32_MAX) return 147; // a hot block was left out
                if (i < hot_from && at == UINT32_MAX) early_missing++;
            }
            if (early_missing != saved2.over || early_missing == 0) return 148;
            // The part is a file as any: a pool that attaches it takes every block it has, and one
            // that attached the whole file keeps what it did not take, an age older, for later.
            if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
            ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
            if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, part.buf, part.len) != 0) return 149;
            if (ir_jit_share_take_all(&sh2) != saved2.blocks) return 150;
            if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
            ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
            if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 151;
            for (uint32_t i = 0; i < 5u; ++i) {
                const IrJitShareBlobHead *bh = ir_jit_share_file_blob(&whole, i, 1);
                if (!ir_jit_share_lookup(&sh2, &hhost, &bh->key, bh->key.pc)) return 152;
            }
            // Ages. A block only its maker used is kept for one save more (IR_JIT_SHARE_KEEP_NEW)
            // and then goes; the five the pool took stay.
            MemStream aged = {0}, next = {0};
            IrJitShareSaved saved3 = {0};
            if (ir_jit_share_save(&sh2, &bid, 0, ms_write, &aged, &saved3) != 0) return 153;
            if (saved3.used != 5u || saved3.kept != pub1 - 5u || saved3.blocks != pub1 || saved3.old) return 154;
            if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
            ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
            if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, aged.buf, aged.len) != 0) return 155;
            for (uint32_t i = 0; i < 5u; ++i) {
                const IrJitShareBlobHead *bh = ir_jit_share_file_blob(&whole, i, 1);
                if (!ir_jit_share_lookup(&sh2, &hhost, &bh->key, bh->key.pc)) return 156;
            }
            if (ir_jit_share_save(&sh2, &bid, 0, ms_write, &next, &saved3) != 0) return 157;
            if (saved3.used != 5u || saved3.kept != 0 || saved3.old != pub1 - 5u || saved3.blocks != 5u) return 158;
            free(aged.buf);
            free(next.buf);
            // One that another instance took from a file is kept through IR_JIT_SHARE_KEEP_SAVES
            // saves in which no instance uses it, each save from the file before it, and then goes.
            aged = (MemStream){0};
            if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
            ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
            if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 170;
            if (ir_jit_share_take_all(&sh2) != pub1) return 171;
            if (ir_jit_share_save(&sh2, &bid, 0, ms_write, &aged, &saved3) != 0) return 172;
            if (saved3.used != pub1 || saved3.kept || saved3.old) return 173;
            IrJitShareFile taken;
            if (ir_jit_share_file_open(&taken, aged.buf, aged.len, &bid, &shape) != 0) return 174;
            IrJitShareKey five[5];
            for (uint32_t i = 0; i < 5u; ++i) {
                const IrJitShareBlobHead *bh = ir_jit_share_file_blob(&taken, i, 1);
                if (!bh) return 175;
                five[i] = bh->key;
            }
            for (unsigned round = 1; round <= IR_JIT_SHARE_KEEP_SAVES + 1u; ++round) {
                if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
                ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
                if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, aged.buf, aged.len) != 0) return 176;
                for (uint32_t i = 0; i < 5u; ++i)
                    if (!ir_jit_share_lookup(&sh2, &hhost, &five[i], five[i].pc)) return 177;
                next = (MemStream){0};
                if (ir_jit_share_save(&sh2, &bid, 0, ms_write, &next, &saved3) != 0) return 178;
                int last = round == IR_JIT_SHARE_KEEP_SAVES + 1u;
                if (saved3.used != 5u || saved3.kept != (last ? 0u : pub1 - 5u) ||
                    saved3.old != (last ? pub1 - 5u : 0u)) return 179;
                free(aged.buf);
                aged = next;
            }
            free(aged.buf);
            free(part.buf);
            free(himg.mem);
        }

        // 7) Valid attach into distinct ASLR addresses (mb2, cb2): the warm run takes its blocks
        //    from the file as it comes to them.
        if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
        ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
        if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 32;
        if (ir_jit_share_loaded_count(&sh2) != 0) return 33;

        // Execute warm run with delta=0, limit=0 so EVERY memory op exercises relocated META+EXE slow-path helpers!
        GuestImage img2;
        if (load_elf(argv[2], &img2) != 0) return 34;
#if defined(IRJIT_GUEST_AARCH64)
        AArch64CpuState st_warm;
        aarch64_cpu_state_init(&st_warm, NULL);
        st_warm.pc = img2.entry; st_warm.sp = GUEST_ARENA_SIZE - 4096u;
#elif defined(IRJIT_GUEST_X86_64)
        X86CpuState st_warm;
        x86_cpu_state_init(&st_warm, NULL);
        st_warm.rip = img2.entry; st_warm.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
#endif
        _Atomic uint64_t pgen2 = 1;
        IrMemory pmem2 = {.ctx = &img2, .delta = 0, .limit = 0, .read = mem_read, .write = mem_write};
        IrCacheHost phost2 = {.ctx = &img2, .guest = pguest, .read_code = guest_read_code, .lift = guest_lift,
                              .generation = &pgen2, .writable = share_ro_writable, .owner = 20};
        IrJit pjit2;
        if (ir_jit_init(&pjit2, host_ir_emit, pa2, 262144, &eops, 10) != 0) return 35;
        ir_jit_enable_fast(&pjit2, NULL, NULL);
        ir_jit_attach_share(&pjit2, &sh2, share_ro_key, NULL);
        while (!img2.exited) {
            IrExit pex = {0}; uint64_t pran = 0;
            if (ir_jit_run(&pjit2, &phost2, &st_warm, &pmem2, 512, &pran, &pex) != 0) return 36;
            if (pex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img2, &st_warm)) break; }
            else if (pex.kind != IR_EXIT_JUMP) return 37;
        }
        uint64_t pub2 = 0, hits2 = 0, took2 = ir_jit_share_loaded_count(&sh2);
        ir_jit_share_stats(&sh2, &pub2, &hits2, NULL, NULL);
        if (img2.exit_code != 42 || strcmp(img1.out_buf, img2.out_buf) != 0 ||
            pjit2.stats.jit_compiled != 0 || pub2 != 0 || took2 != pub1 || hits2 != pub1) {
            fprintf(stderr, "ASLR persistence warm run failed: rc=%d compiled=%llu pub=%llu/%llu took=%llu hits=%llu\n",
                    img2.exit_code, (unsigned long long)pjit2.stats.jit_compiled,
                    (unsigned long long)pub2, (unsigned long long)pub1, (unsigned long long)took2,
                    (unsigned long long)hits2);
            return 38;
        }

        ir_jit_destroy(&pjit2);

        // 8) The same file of the same identity (the key share_ro_key gives says nothing changed)
        //    with other code in it: the program's exit status, 42, made 43 where it is loaded. A
        //    block is taken only when the guest code it was made from is the code that is there
        //    now, so the changed block is translated again and the others are taken; a pool that
        //    believed the key would exit with 42.
        {
            GuestImage img3;
            if (load_elf(argv[2], &img3) != 0) return 160;
#if defined(IRJIT_GUEST_AARCH64)
            static const uint8_t was[2][4] = {{0x40, 0x05, 0x80, 0x52}, {0x40, 0x05, 0x80, 0xd2}}; // mov w0/x0, #42
            static const uint8_t now[2][4] = {{0x60, 0x05, 0x80, 0x52}, {0x60, 0x05, 0x80, 0xd2}}; // #43
            const size_t step = 4, len = 4;
            AArch64CpuState st3;
            aarch64_cpu_state_init(&st3, NULL);
            st3.pc = img3.entry; st3.sp = GUEST_ARENA_SIZE - 4096u;
#elif defined(IRJIT_GUEST_X86_64)
            static const uint8_t was[2][5] = {{0xbf, 0x2a, 0, 0, 0}, {0xbf, 0x2a, 0, 0, 0}}; // mov edi, 42
            static const uint8_t now[2][5] = {{0xbf, 0x2b, 0, 0, 0}, {0xbf, 0x2b, 0, 0, 0}};
            const size_t step = 1, len = 5;
            X86CpuState st3;
            x86_cpu_state_init(&st3, NULL);
            st3.rip = img3.entry; st3.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u;
#endif
            unsigned changed = 0;
            for (size_t at = 0x10000u; at + len <= 0x80000u; at += step)
                for (unsigned v = 0; v < 2u; ++v)
                    if (memcmp(img3.mem + at, was[v], len) == 0) {
                        memcpy(img3.mem + at, now[v], len);
                        changed++;
                        break;
                    }
            if (changed == 0) return 161;
            if (ir_jit_share_init(&sh2, mb2, mcap, cb2, ccap, &sops) != 0) return 28;
            ir_jit_share_set_reloc_emitter(&sh2, host_ir_emit_reloc, 0);
            if (ir_jit_share_attach(&sh2, &pguest, 1, &bid, stream.buf, stream.len) != 0) return 162;
            _Atomic uint64_t pgen3 = 1;
            IrMemory pmem3 = {.ctx = &img3, .delta = 0, .limit = 0, .read = mem_read, .write = mem_write};
            IrCacheHost phost3 = {.ctx = &img3, .guest = pguest, .read_code = guest_read_code, .lift = guest_lift,
                                  .generation = &pgen3, .writable = share_ro_writable, .owner = 40};
            IrJit pjit3;
            if (ir_jit_init(&pjit3, host_ir_emit, pa2, 262144, &eops, 10) != 0) return 163;
            ir_jit_enable_fast(&pjit3, NULL, NULL);
            ir_jit_attach_share(&pjit3, &sh2, share_ro_key, NULL);
            while (!img3.exited) {
                IrExit pex = {0}; uint64_t pran = 0;
                if (ir_jit_run(&pjit3, &phost3, &st3, &pmem3, 512, &pran, &pex) != 0) return 164;
                if (pex.kind == IR_EXIT_SYSCALL) { if (handle_syscall(&img3, &st3)) break; }
                else if (pex.kind != IR_EXIT_JUMP) return 165;
            }
            uint64_t took3 = ir_jit_share_loaded_count(&sh2);
            if (img3.exit_code != 43 || strcmp(img1.out_buf, img3.out_buf) != 0 || pjit3.stats.jit_compiled == 0 ||
                took3 == 0 || took3 > pub1) {
                fprintf(stderr, "changed code under an unchanged key: rc=%d compiled=%llu took=%llu of %llu\n",
                        img3.exit_code, (unsigned long long)pjit3.stats.jit_compiled, (unsigned long long)took3,
                        (unsigned long long)pub1);
                return 166;
            }
            ir_jit_destroy(&pjit3);
            free(img3.mem);
        }

        free(img1.mem); free(img2.mem); free(stream.buf);
        munmap(mb1, mcap); munmap(cb1, ccap);
        munmap(mb2, mcap); munmap(cb2, ccap);
        munmap(pa1, 262144); munmap(pa2, 262144);
    }
    size_t n = strlen(msg2);
    while (n > 0 && (msg2[n - 1] == '\n' || msg2[n - 1] == '\r')) msg2[--n] = '\0';
    printf("  %s | %s | lockstep(-O0=%llu blk, -O2=%llu blk) + 500-blk IR fuzz 100%% MATCH | jit=%llu/%llu fallback=%llu/%llu | SMC+fault=ok | flushes=%llu | %.1fms\n",
           label, msg2, (unsigned long long)b0, (unsigned long long)b2,
           (unsigned long long)st0.jit_compiled, (unsigned long long)st2.jit_compiled,
           (unsigned long long)st0.interp_fallbacks, (unsigned long long)st2.interp_fallbacks,
           (unsigned long long)flushes, elapsed);
    return 0;
}
EOF

# ---- 3. Build & run x86-64 host -> AArch64 ELF (-O0 & -O2 lockstep + SMC + fault) ----
if [ "$arch" = "x86_64" ] || { [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; }; then
    x64_flags=""
    x64_run=""
    if [ "$arch" != "x86_64" ]; then
        x64_flags="-arch x86_64"
        x64_run="arch -x86_64"
    fi
    # shellcheck disable=SC2046,SC2086
    ${CC:-cc} -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
        $x64_flags -DIRJIT_GUEST_AARCH64 -Iruntime -Iruntime/host/posix \
        "$out/runner.c" \
        $(runtime_sources runtime ir ir-emit-x86_64 ir-aarch64 softfloat3) \
        -lm -o "$out/x64_runs_a64"
    # shellcheck disable=SC2086
    $x64_run "$out/x64_runs_a64" "$out/guest_aarch64_O0.elf" "$out/guest_aarch64_O2.elf" "x86-64 host -> AArch64 ELF"
fi

# ---- 4. Build & run AArch64 host -> x86-64 ELF (-O0 & -O2 lockstep + SMC + fault) ----
if [ "$arch" = "arm64" ] || [ "$arch" = "aarch64" ]; then
    a64_san="-fsanitize=undefined"
    if printf 'int main(void){return 0;}\n' | ${CC:-cc} -x c - -fsanitize=address,undefined -o "$out/san_probe" >/dev/null 2>&1; then
        a64_san="-fsanitize=address,undefined"
    fi
    # shellcheck disable=SC2046,SC2086
    ${CC:-cc} -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror $a64_san -fno-sanitize-recover=all \
        -DIRJIT_GUEST_X86_64 -Iruntime -Iruntime/host/posix \
        $(runtime_cflags runtime softfloat3) \
        "$out/runner.c" \
        $(runtime_sources runtime ir ir-emit-aarch64 ir-x86_64 x86_64-decode abi softfloat3) \
        -lm -o "$out/a64_runs_x64"
    "$out/a64_runs_x64" "$out/guest_x86_64_O0.elf" "$out/guest_x86_64_O2.elf" "AArch64 host -> x86-64 ELF"
fi

printf 'IR_JIT_CROSS_ARCH_OK\n'
