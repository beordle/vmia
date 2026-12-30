#!/bin/sh
# End-to-end verification for Path B2 (refactor/56-host-emit.md):
#   Running a REAL full-musl statically linked AArch64 Linux ELF (printf + malloc + uname + getpid)
#   on an x86-64 host via VMIA's cross-arch IR JIT (aarch64/lift.c -> ir_jit.c -> emit_x86_64.c).
#
#   - When invoked with `/path/to/vmia` on Linux x86-64: runs `vmia run --root ... /musl_a64.elf`
#     directly through `worker/linux_x86_64.c` + `worker/cross_elf.c` + `core/`.
#   - On any x86-64 / macOS Rosetta host (without args): runs the full-musl AArch64 ELF directly
#     through `ir_jit_run` (`aarch64/lift.c` -> `ir_x64_emit`) with real ELF auxv & musl syscalls.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
vmia_bin=${1:-}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

os=$(uname -s)
arch=$(uname -m)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "cross_aarch64_elf_smoke: zig not found (set ZIG=...)" >&2
    exit 1
fi

# ---- 1. Compile REAL full-musl static AArch64 Linux ELF ----
cat >"$out/musl_app.c" <<'EOF'
#include "core/util/sha256.h"
#include "zstd.h"
#include <arm_neon.h>
#include <complex.h>
#include <math.h>
#include <regex.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static const uint8_t k_zstd_frame[844] = {
    0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x68, 0xfd, 0x19, 0x00, 0x0a, 0x50, 0x34, 0x0b, 0x1a, 0x70, 0x49,
    0x4a, 0xf2, 0xad, 0x75, 0x93, 0x44, 0x60, 0x35, 0x43, 0x91, 0x95, 0x33, 0xfe, 0x34, 0x0a, 0x29,
    0x42, 0x8a, 0x41, 0xf5, 0x7f, 0x59, 0xef, 0x05, 0xb8, 0x00, 0xa6, 0x00, 0xa7, 0x00, 0x02, 0xcb,
    0x11, 0x91, 0xfb, 0x86, 0xc6, 0xc1, 0xa3, 0xf4, 0xb5, 0x4b, 0xc0, 0x6a, 0xa2, 0x27, 0x5f, 0x91,
    0x4e, 0xd3, 0xe3, 0xf2, 0xa6, 0x19, 0x8e, 0x9f, 0x12, 0x42, 0x42, 0x49, 0xbb, 0xa5, 0xa1, 0x9e,
    0x58, 0x7e, 0xe1, 0x86, 0x22, 0xb6, 0xcb, 0xe9, 0x06, 0x2d, 0xa2, 0xc0, 0x4f, 0x59, 0xed, 0x10,
    0x22, 0xe1, 0x5c, 0x4a, 0x36, 0x49, 0xa1, 0x2f, 0x89, 0xa3, 0xd2, 0xb4, 0xd7, 0x79, 0x16, 0xa4,
    0x9a, 0xc3, 0x3b, 0x92, 0xd6, 0xde, 0xd1, 0xfe, 0x8d, 0x32, 0x8a, 0xc6, 0xce, 0x4d, 0xdc, 0x05,
    0xe6, 0xce, 0x57, 0xe0, 0xb6, 0x4a, 0x21, 0x4e, 0x4d, 0x46, 0x74, 0x91, 0xfa, 0x10, 0x9b, 0x9e,
    0x95, 0xb2, 0xe7, 0xdd, 0x21, 0x42, 0xa0, 0xf2, 0xd5, 0x61, 0x78, 0x6b, 0x78, 0xcd, 0xea, 0x21,
    0x0e, 0xc3, 0x13, 0x75, 0x12, 0x49, 0xe9, 0x78, 0x22, 0xc9, 0x18, 0xab, 0x3f, 0xa3, 0x91, 0xd9,
    0x3d, 0x6e, 0x95, 0x56, 0x48, 0x0a, 0x7b, 0x51, 0x60, 0x55, 0x23, 0x7c, 0x2a, 0x30, 0x9f, 0x07,
    0x60, 0x40, 0x01, 0x01, 0x3f, 0x30, 0x08, 0xe0, 0xe0, 0x00, 0x1c, 0x18, 0x24, 0xf0, 0x83, 0x82,
    0x01, 0x7e, 0xa0, 0xe0, 0x97, 0x02, 0x18, 0x38, 0x40, 0x40, 0x70, 0x03, 0x83, 0x03, 0x0e, 0x18,
    0x38, 0x41, 0x41, 0x01, 0x08, 0x04, 0xa3, 0x4a, 0x51, 0xb3, 0x70, 0x12, 0x8a, 0x3b, 0x83, 0xf4,
    0xc9, 0x20, 0xc2, 0xb0, 0x48, 0x3d, 0x37, 0x15, 0x13, 0xef, 0xf8, 0x72, 0x2e, 0x35, 0xb6, 0x5d,
    0x37, 0x10, 0xae, 0x12, 0xfc, 0xd4, 0xc1, 0x0a, 0x64, 0x94, 0x63, 0x62, 0x68, 0x0b, 0x05, 0x7f,
    0xd8, 0x64, 0x42, 0x49, 0xdc, 0xae, 0x68, 0xb8, 0xb3, 0x7a, 0xd9, 0x11, 0x1b, 0x83, 0x7b, 0x2a,
    0x3e, 0x81, 0x23, 0xc9, 0x07, 0x89, 0xf4, 0x11, 0xde, 0x3b, 0xcf, 0xb7, 0xa8, 0x62, 0x29, 0x31,
    0x57, 0x22, 0xc6, 0xd0, 0x32, 0xf2, 0x39, 0xe8, 0x72, 0x44, 0x11, 0x47, 0x91, 0x4d, 0x76, 0xc9,
    0x7e, 0x21, 0x8c, 0x12, 0x1a, 0xdf, 0x7a, 0xb4, 0x30, 0x61, 0x79, 0x31, 0x0e, 0x2d, 0x92, 0x78,
    0xda, 0xb6, 0x09, 0xbd, 0xe1, 0x73, 0x5a, 0x78, 0x4d, 0x9b, 0xce, 0x79, 0x43, 0xc2, 0x84, 0x7e,
    0x91, 0x93, 0x6f, 0xc8, 0xb8, 0x1e, 0x11, 0x34, 0x44, 0xb1, 0xa7, 0x99, 0x35, 0x32, 0xf5, 0xb1,
    0x96, 0x8b, 0xa0, 0xcd, 0x8f, 0x46, 0xe9, 0x2c, 0xcc, 0xdb, 0xbc, 0x4a, 0x8a, 0xa0, 0x61, 0xeb,
    0x44, 0x42, 0xdd, 0x6c, 0xef, 0xc7, 0xc6, 0xb0, 0xd8, 0x13, 0xe4, 0x1c, 0x48, 0x0a, 0x69, 0x82,
    0x4b, 0xbf, 0x71, 0x68, 0x5a, 0xad, 0x37, 0xc1, 0x21, 0x14, 0x12, 0xc6, 0x2b, 0x10, 0xba, 0x0d,
    0xc3, 0x4e, 0x6d, 0x2b, 0x66, 0x0b, 0x7f, 0x98, 0x97, 0x1c, 0x1f, 0xcd, 0x79, 0xc7, 0x0d, 0x22,
    0xcb, 0xaf, 0x56, 0xc0, 0x1e, 0x27, 0xae, 0xa9, 0x44, 0xaa, 0xb3, 0x9e, 0x28, 0x34, 0x43, 0xee,
    0x1e, 0x8f, 0x08, 0x31, 0x6b, 0xf2, 0xb3, 0x3c, 0x15, 0x25, 0xdc, 0xad, 0x42, 0x97, 0x13, 0xa3,
    0x5f, 0x34, 0xb4, 0x63, 0xcb, 0x9c, 0xe6, 0xb3, 0x85, 0xc7, 0x12, 0xb2, 0x71, 0x26, 0xc4, 0x48,
    0xc9, 0xd9, 0x77, 0x58, 0x73, 0xe9, 0xe4, 0xab, 0xd8, 0xa9, 0xd5, 0x2d, 0xcf, 0x30, 0xb2, 0xe7,
    0x1a, 0x8f, 0x5d, 0xa3, 0x78, 0x44, 0xf8, 0xb1, 0x5a, 0xa0, 0x31, 0xe8, 0xb6, 0x82, 0xad, 0xb9,
    0xe8, 0x4b, 0x69, 0x44, 0x25, 0x91, 0x53, 0x66, 0x5e, 0x28, 0xbb, 0x8f, 0x62, 0x10, 0xc2, 0xca,
    0xf5, 0xf9, 0xc6, 0x50, 0x84, 0x9c, 0xaf, 0x21, 0x8f, 0xdb, 0xcd, 0x6b, 0x75, 0xc1, 0x71, 0x2d,
    0x9e, 0x54, 0x90, 0x20, 0x89, 0x3a, 0xce, 0xaf, 0x6c, 0x95, 0xec, 0x42, 0x6e, 0x64, 0xac, 0x96,
    0x24, 0x7c, 0x05, 0x05, 0x8a, 0x20, 0x88, 0x3b, 0xf4, 0x4a, 0x08, 0xc9, 0xb8, 0x32, 0x9e, 0x23,
    0x43, 0x26, 0xd1, 0x1d, 0x45, 0xa0, 0x42, 0x46, 0xf5, 0x2f, 0xcc, 0xaa, 0xf6, 0xcd, 0xad, 0x91,
    0x94, 0x92, 0x99, 0x2f, 0xee, 0xdb, 0xb5, 0x15, 0xa7, 0x2d, 0x3d, 0x34, 0x5d, 0x9f, 0xd2, 0x23,
    0x66, 0x11, 0xf6, 0x9c, 0xac, 0x54, 0x3c, 0xc8, 0x17, 0xc9, 0xe0, 0xc6, 0x72, 0xd7, 0xb3, 0x2b,
    0x2b, 0x0a, 0x4f, 0xdb, 0xee, 0x40, 0x8a, 0x8e, 0x35, 0xc6, 0x2e, 0x9c, 0xfe, 0xa8, 0x34, 0x08,
    0xcd, 0x71, 0x9b, 0x57, 0x09, 0x26, 0xc6, 0x34, 0x9f, 0xc8, 0xf4, 0xe5, 0x08, 0xe5, 0x43, 0x03,
    0x67, 0x10, 0x1e, 0x78, 0x16, 0x9d, 0xa8, 0x59, 0xc2, 0x37, 0x14, 0x31, 0x4a, 0x51, 0x5d, 0xfb,
    0x2c, 0xb7, 0xd4, 0x3e, 0x99, 0x99, 0x8c, 0x38, 0x72, 0x5c, 0x52, 0x92, 0x37, 0xef, 0xa7, 0x96,
    0x85, 0x70, 0xfb, 0x96, 0x2b, 0xb4, 0xa9, 0xe7, 0x85, 0xa3, 0xc6, 0x48, 0xc8, 0xd3, 0x15, 0x6f,
    0xe8, 0x21, 0x3e, 0x43, 0xa6, 0x65, 0x4e, 0x4b, 0x9d, 0x4b, 0x20, 0x0b, 0x23, 0xfe, 0x12, 0x09,
    0xc2, 0xb1, 0x72, 0x9d, 0x67, 0xe9, 0xad, 0xe4, 0x0c, 0x0f, 0x80, 0x88, 0xa8, 0x11, 0x50, 0x10,
    0x22, 0x2c, 0x6e, 0xfb, 0x19, 0xa0, 0x17, 0x95, 0xd2, 0x01, 0x22, 0x08, 0x88, 0x08, 0xfe, 0xff,
    0x9f, 0x3f, 0x6a, 0xca, 0x54, 0xa6, 0x5c, 0xb1, 0x64, 0xdd, 0x22, 0x8d, 0xe0, 0x8c, 0xba, 0xb6,
    0x9b, 0x28, 0x55, 0x65, 0x75, 0x61, 0x8d, 0xac, 0x3b, 0xab, 0xb4, 0x75, 0xd5, 0x95, 0x35, 0xc1,
    0x07, 0x8c, 0xb6, 0x34, 0x69, 0x4f, 0x56, 0x4d, 0xd9, 0x5e, 0xe6, 0x54, 0x9b, 0xce, 0xd4, 0x75,
    0xbb, 0x36, 0xaf, 0xdf, 0xd6, 0x1a, 0xd4, 0x2b, 0xcb, 0xb6, 0x9a, 0xea, 0x94, 0xfe, 0x03, 0x9d,
    0x1d, 0x47, 0xbb, 0xb5, 0xad, 0x27, 0xdb, 0xf4, 0x0d, 0xec, 0xb4, 0xa4, 0xd4, 0xb4, 0xb2, 0xb5,
    0x06, 0xd3, 0xbd, 0xe6, 0x05, 0x01, 0x46, 0x15, 0x74, 0xbd, 0xdf, 0x8b
};

static jmp_buf g_jb;
static __attribute__((noinline)) void jump_target(int v) { longjmp(g_jb, v); }

static __attribute__((noinline)) double vec_dot_f64(const double *a, const double *b, int n) {
    double s = 0.0;
    for (int i = 0; i < n; ++i) s += a[i] * b[i];
    return s;
}
static __attribute__((noinline)) float vec_dot_f32(const float *a, const float *b, int n) {
    float s = 0.0f;
    for (int i = 0; i < n; ++i) s += a[i] * b[i];
    return s;
}
static __attribute__((noinline)) void vec_ops_f32(float *dst, const float *a, const float *b, int n) {
    for (int i = 0; i < n; ++i) {
        float x = fabsf(a[i]) + (-b[i]);
        float y = sqrtf(x * x + 1.0f);
        dst[i] = fmaxf(fminf(y, 10.0f), -10.0f);
    }
}
static __attribute__((noinline)) void vec_ops_f64(double *dst, const double *a, const double *b, int n) {
    for (int i = 0; i < n; ++i) {
        double x = fabs(a[i]) + (-b[i]);
        double y = sqrt(x * x + 1.0);
        dst[i] = fmax(fmin(y, 10.0), -10.0);
    }
}
static __attribute__((noinline)) void vec_cvt(int32_t *di, float *df, const float *sf, const int32_t *si, int n) {
    for (int i = 0; i < n; ++i) {
        di[i] = (int32_t)sf[i];
        df[i] = (float)si[i] * 0.5f;
    }
}
static __attribute__((noinline)) int32_t vec_i32_red(const int32_t *a, const int32_t *b, int n) {
    int32_t s = 0;
    for (int i = 0; i < n; ++i) {
        int32_t d = a[i] - b[i];
        s += (d < 0 ? -d : d);
    }
    return s;
}
static __attribute__((noinline)) void cmplx_mul(double _Complex *dst, const double _Complex *a, const double _Complex *b, int n) {
    for (int i = 0; i < n; ++i) dst[i] = a[i] * b[i] + (1.0 - 0.5 * I);
}
static __attribute__((noinline)) void rgba_blend(uint8_t *dst, const uint8_t *src, int npix) {
    for (int i = 0; i < npix; ++i) {
        int r = src[4*i+0], g = src[4*i+1], b = src[4*i+2], a = src[4*i+3];
        int lum = (r * 77 + g * 150 + b * 29 + 128) >> 8;
        int nr = r + ((lum - r) >> 1), ng = g + ((lum - g) >> 1), nb = b + ((lum - b) >> 1);
        dst[4*i+0] = (uint8_t)(nr < 0 ? 0 : nr > 255 ? 255 : nr);
        dst[4*i+1] = (uint8_t)(ng < 0 ? 0 : ng > 255 ? 255 : ng);
        dst[4*i+2] = (uint8_t)(nb < 0 ? 0 : nb > 255 ? 255 : nb);
        dst[4*i+3] = (uint8_t)(a > 200 ? 255 : a + 55);
    }
}
static __attribute__((noinline)) uint64_t powmod64(uint64_t base, uint64_t exp, uint64_t mod) {
    uint64_t r = 1 % mod;
    base %= mod;
    while (exp) {
        if (exp & 1) r = (uint64_t)(((__uint128_t)r * base) % mod);
        base = (uint64_t)(((__uint128_t)base * base) % mod);
        exp >>= 1;
    }
    return r;
}
static __attribute__((noinline)) int fp_cmp_cases(double a, double b) {
    int r = 0;
    if (a < b && b < 10.0) r |= 1;
    if (a == b || a > 5.0) r |= 2;
    if (!(a <= b)) r |= 4;
    if (isnan(a) || isnan(b)) r |= 8;
    if (((a < b) ? (a + 1.0) : (b - 1.0)) > 0.0) r |= 16;
    return r;
}
static __attribute__((noinline)) int16_t i16_max(const int16_t *a, int n) {
    int16_t m = a[0];
    for (int i = 1; i < n; ++i) if (a[i] > m) m = a[i];
    return m;
}
static __attribute__((noinline)) uint8_t u8_min(const uint8_t *a, int n) {
    uint8_t m = a[0];
    for (int i = 1; i < n; ++i) if (a[i] < m) m = a[i];
    return m;
}
static __attribute__((noinline)) uint32_t bit_ops(const uint32_t *a, int n) {
    uint32_t s = 0;
    for (int i = 0; i < n; ++i) {
        uint32_t v = a[i] ? a[i] : 1u;
        s ^= (uint32_t)__builtin_popcount(v) * 31u + (uint32_t)__builtin_clz(v) * 17u +
             (uint32_t)__builtin_ctz(v) * 13u + __builtin_bswap32(v);
    }
    return s;
}
static __attribute__((noinline)) uint64_t atomic_torture(void) {
    _Atomic uint8_t a8 = 10; _Atomic uint16_t a16 = 1000;
    _Atomic uint32_t a32 = 0x12345678u; _Atomic uint64_t a64 = UINT64_C(0x1122334455667788);
    atomic_fetch_add(&a8, 5);
    uint8_t e8 = 15; atomic_compare_exchange_strong(&a8, &e8, 42);
    atomic_fetch_xor(&a16, 0x0f0f);
    uint16_t e16 = 1000 ^ 0x0f0f; atomic_compare_exchange_strong(&a16, &e16, 0x4321);
    atomic_fetch_or(&a32, 0xf000000fu); atomic_fetch_and(&a32, 0x0fffffffu);
    uint64_t old64 = atomic_exchange(&a64, UINT64_C(0xdeadbeefcafebabe));
    atomic_fetch_sub(&a64, 0x1000u);
    return (uint64_t)atomic_load(&a8) ^ ((uint64_t)atomic_load(&a16) << 8) ^
           ((uint64_t)atomic_load(&a32) << 16) ^ atomic_load(&a64) ^ old64;
}

static uint64_t neon_hash_bytes(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * UINT64_C(1099511628211);
    return h;
}
static __attribute__((noinline)) void t_lane_ldst(uint32_t *mem32, uint32_t *out) {
    uint32x4_t v = vld1q_u32(mem32);
    v = vld1q_lane_u32(&mem32[5], v, 2);
    vst1q_lane_u32(&mem32[7], v, 1);
    vst1q_u32(out, v);
}
static __attribute__((noinline)) void t_fmaxminv(const float *fa, float *out) {
    float32x4_t fv = vld1q_f32(fa);
    out[0] = vmaxvq_f32(fv); out[1] = vminvq_f32(fv);
    out[2] = vmaxnmvq_f32(fv); out[3] = vminnmvq_f32(fv);
}
static __attribute__((noinline)) void t_hadd_qn(const uint8_t *a, const uint8_t *b, const int16_t *s16, uint8_t *out) {
    uint8x16_t u8a = vld1q_u8(a), u8b = vld1q_u8(b);
    vst1q_u8(out + 0, vhaddq_u8(u8a, u8b));
    vst1q_u8(out + 16, vrhaddq_u8(u8a, u8b));
    int16x8_t s = vld1q_s16(s16);
    vst1_s8((int8_t *)(out + 32), vqmovn_s16(s));
    vst1_u8(out + 40, vqmovun_s16(s));
}
static __attribute__((noinline)) void t_indexed(const int32_t *ia, const int32_t *ib, const float *fa, int32_t *iout, float *fout) {
    int32x4_t a = vld1q_s32(ia), b = vld1q_s32(ib);
    float32x4_t fv = vld1q_f32(fa);
    vst1q_s32(iout + 0, vmulq_laneq_s32(a, b, 2));
    vst1q_s32(iout + 4, vmlaq_laneq_s32(a, b, b, 1));
    vst1q_s32(iout + 8, vmlsq_laneq_s32(a, b, b, 3));
    vst1q_f32(fout + 0, vfmaq_laneq_f32(fv, fv, fv, 1));
    vst1q_f32(fout + 4, vfmsq_laneq_f32(fv, fv, fv, 2));
}
static __attribute__((noinline)) void t_fp_pair(const float *fa, const float *fb, float *out) {
    float32x4_t a = vld1q_f32(fa), b = vld1q_f32(fb);
    vst1q_f32(out + 0, vpaddq_f32(a, b));
    vst1q_f32(out + 4, vpmaxq_f32(a, b));
    vst1q_f32(out + 8, vpminq_f32(a, b));
}
static __attribute__((noinline)) void t_qdmulh(const int16_t *a, const int16_t *b, int16_t *out) {
    int16x8_t x = vld1q_s16(a), y = vld1q_s16(b);
    vst1q_s16(out + 0, vqdmulhq_s16(x, y));
    vst1q_s16(out + 8, vqrdmulhq_s16(x, y));
}

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int main(void) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    if (uname(&u) != 0) return 10;

    // Exercise musl qsort (function pointer callbacks), malloc/realloc/free, sscanf, snprintf, clock_gettime
    int *nums = (int *)malloc(16 * sizeof(int));
    if (!nums) return 11;
    nums = (int *)realloc(nums, 64 * sizeof(int));
    if (!nums) return 12;
    for (int i = 0; i < 64; ++i) nums[i] = (i * 37 + 13) % 64;
    qsort(nums, 64, sizeof(int), cmp_int);
    for (int i = 0; i < 64; ++i) if (nums[i] != i) return 13;
    free(nums);

    int parsed_a = 0, parsed_b = 0;
    if (sscanf("k=1234,v=-5678", "k=%d,v=%d", &parsed_a, &parsed_b) != 2) return 14;
    if (parsed_a != 1234 || parsed_b != -5678) return 15;

    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 16;

    // Real Facebook Zstandard decompression (Huffman + FSE + LZ77 + xxHash64) + real SHA-256!
    uint8_t *decomp = (uint8_t *)malloc(8192);
    if (!decomp) return 18;
    size_t dlen = ZSTD_decompress(decomp, 8192, k_zstd_frame, sizeof(k_zstd_frame));
    if (ZSTD_isError(dlen) || dlen != 7040) return 19;
    uint8_t digest[32];
    sha256(decomp, dlen, digest);
    free(decomp);
    char hex[65];
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) { hex[2 * i] = hx[digest[i] >> 4]; hex[2 * i + 1] = hx[digest[i] & 0xf]; }
    hex[64] = '\0';
    if (strcmp(hex, "6334f11442ad4da523d08130cd2835f4d6e072eee2a42e9b126a4dbd633690d8") != 0) return 20;

    // Real musl libm (sin, cos, sqrt, log, exp, pow, strtod) across all 4 rem_pio2 quadrants
    // (exercises AArch64 NEON INS/DUP element instructions in musl's vectorized __sin/__cos)
    double x = strtod("1.234567", NULL);
    const double qs[] = {0.1, x, 2.5, -3.7, 10.0};
    for (int i = 0; i < 5; ++i) {
        double s = sin(qs[i]), c = cos(qs[i]);
        if (fabs(s * s + c * c - 1.0) > 1e-12) return 21;
    }
    double m = sin(x) * sin(x) + cos(x) * cos(x) + sqrt(16.0) + log(exp(2.5)) + pow(2.0, 5.0);
    // 1.0 + 4.0 + 2.5 + 32.0 = 39.5
    if (fabs(m - 39.5) > 1e-9) return 22;

    // Real musl POSIX regex (regcomp + regexec + capture groups)
    regex_t re;
    regmatch_t pm[3];
    if (regcomp(&re, "vmia-([a-z0-9]+)-([0-9]+)", REG_EXTENDED) != 0) return 23;
    const char *hay = "prefix vmia-aarch64-2026 suffix";
    if (regexec(&re, hay, 3, pm, 0) != 0) return 24;
    if (pm[1].rm_eo - pm[1].rm_so != 7 || memcmp(hay + pm[1].rm_so, "aarch64", 7) != 0) return 25;
    if (pm[2].rm_eo - pm[2].rm_so != 4 || memcmp(hay + pm[2].rm_so, "2026", 4) != 0) return 26;
    regfree(&re);

    // Real musl setjmp/longjmp (callee-saved GPRs x19-x30, sp, FP regs d8-d15)
    volatile int sj_seen = 0;
    int sj_v = setjmp(g_jb);
    if (sj_v == 0) {
        sj_seen = 1;
        jump_target(77);
    }
    if (sj_v != 77 || sj_seen != 1) return 27;

    // Full double + float libm torture (FCVTAS/FCVTAU via lround/llround, trig, hyperbolic, rem, rounding)
    double d_sum = tan(0.7) + asin(0.5) + acos(0.5) + atan(1.0) + atan2(1.0, 2.0) +
                   sinh(0.5) + cosh(0.5) + tanh(0.5) + cbrt(27.0) + hypot(3.0, 4.0) +
                   fma(2.5, 4.0, 1.5) + fmod(7.5, 2.0) + remainder(7.5, 2.0) +
                   floor(2.7) + ceil(2.3) + trunc(-2.7) + round(2.5) + rint(2.5) +
                   (double)lround(2.6) + (double)llround(-3.6) +
                   fmin(3.0, 5.0) + fmax(3.0, 5.0) + copysign(2.0, -1.0) + ldexp(1.5, 3);
    int fe = 0;
    d_sum += frexp(12.0, &fe) + (double)fe;
    double ip = 0.0;
    d_sum += modf(3.75, &ip) + ip;
    if (fabs(d_sum - 59.772968908) > 1e-6) return 28;

    float f_sum = sinf(1.2f) + cosf(1.2f) + tanf(0.7f) + atan2f(1.0f, 2.0f) +
                  sqrtf(9.0f) + expf(1.0f) + logf(2.7182818f) + powf(2.0f, 4.0f) +
                  fmaf(2.5f, 4.0f, 1.5f) + roundf(2.5f) + (float)lroundf(2.6f);
    if (fabsf(f_sum - 42.818611f) > 1e-4f) return 29;

    // Auto-vectorized NEON FP/int loops (FMOV vec imm, FMLA, FMAXNM/FMINNM, FABS, FNEG, FSQRT, FCVTZS, FCVTN/L, SABD/SABA)
    double da[64], db[64], dd[64];
    float fa[64], fb[64], fd[64];
    int32_t ia[64], ib[64], id[64];
    for (int i = 0; i < 64; ++i) {
        da[i] = (double)(i - 32) * 0.25; db[i] = (double)(i % 7) - 3.0;
        fa[i] = (float)da[i]; fb[i] = (float)db[i];
        ia[i] = i * 13 - 200; ib[i] = i * 5 - 100;
    }
    double ddot = vec_dot_f64(da, db, 64);
    float fdot = vec_dot_f32(fa, fb, 64);
    vec_ops_f32(fd, fa, fb, 64);
    vec_ops_f64(dd, da, db, 64);
    vec_cvt(id, fd, fa, ia, 64);
    int32_t ired = vec_i32_red(ia, ib, 64);
    double vsum = ddot + fdot + (double)ired;
    for (int i = 0; i < 64; ++i) vsum += dd[i] + fd[i] + (double)id[i];
    if (fabs(vsum - 18142.173763) > 1e-3) return 30;

    // Complex (FCCMP + SHRN), RGBA (LD4 + TBL + SSRA + UQADD), 128-bit powmod, LD1R, CLZ+UADDLP, C11 atomics
    double _Complex ca[32], cb[32], cd[32];
    for (int i = 0; i < 32; ++i) {
        ca[i] = (i - 16) * 0.5 + (i % 5 - 2) * I;
        cb[i] = (i % 7 - 3) * 0.25 + (i * 0.125) * I;
    }
    cmplx_mul(cd, ca, cb, 32);
    double csum = 0.0;
    for (int i = 0; i < 32; ++i) csum += creal(cd[i]) * 1.1 + cimag(cd[i]) * 0.9;
    if (fabs(csum - 167.712500) > 1e-6) return 31;

    uint8_t rsrc[256], rdst[256];
    for (int i = 0; i < 256; ++i) rsrc[i] = (uint8_t)((i * 73 + 19) & 0xff);
    rgba_blend(rdst, rsrc, 64);
    uint32_t rhash = 2166136261u;
    for (int i = 0; i < 256; ++i) rhash = (rhash ^ rdst[i]) * 16777619u;
    if (rhash != 0x2d6064edu) return 32;

    if (powmod64(UINT64_C(0x123456789abcdef1), UINT64_C(0x9876543210fedcba), UINT64_C(0xffffffffffffffc5))
        != UINT64_C(0xb68b4ada36fbb35e)) return 33;

    volatile double nanv = NAN, zpos = 0.0, zneg = -0.0;
    int fc = fp_cmp_cases(1.0, 2.0) ^ (fp_cmp_cases(nanv, 2.0) << 5) ^
             (fp_cmp_cases(2.0, nanv) << 10) ^ (fp_cmp_cases(zpos, zneg) << 15) ^
             (fp_cmp_cases(6.0, 2.0) << 20);
    if (fc != 0x01613391) return 34;

    int16_t i16a[64]; uint8_t u8a[64]; uint32_t u32a[64];
    for (int i = 0; i < 64; ++i) {
        i16a[i] = (int16_t)(((i * 53) % 64) * 100 - 3000);
        u8a[i] = (uint8_t)(((i * 29 + 7) % 200) + 12);
        u32a[i] = (uint32_t)(i * 0x01010101u + 0x1234567u);
    }
    if (i16_max(i16a, 64) + u8_min(u8a, 64) != 3314) return 35;
    if (bit_ops(u32a, 64) != 0xc0c000ecu) return 36;
    if (atomic_torture() != UINT64_C(0xcf8f8f9fc9a4fc1c)) return 37;

    // Direct NEON intrinsics: single-lane LD1/ST1, FMAXV/FMINV, UHADD/URHADD, SQXTN/SQXTUN, indexed MUL/MLA/MLS/FMLA/FMLS, FMAXP/FMINP, SQDMULH/SQRDMULH
    uint32_t m32[8] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 5, 6, 7, 8}, o32[4];
    t_lane_ldst(m32, o32);
    if (neon_hash_bytes(neon_hash_bytes(1, m32, sizeof(m32)), o32, sizeof(o32)) != UINT64_C(0x725025894897d187)) return 38;
    float nfa[4] = {-3.5f, 7.25f, 1.5f, -9.0f}, nfb[4] = {2.0f, -1.0f, 8.0f, 4.0f}, nfm[4], nfp[12], nfi[8];
    t_fmaxminv(nfa, nfm);
    if (neon_hash_bytes(1, nfm, sizeof(nfm)) != UINT64_C(0xf84c0d54d35bf4a1)) return 39;
    uint8_t nu8a[16] = {10,200,255,1,50,60,70,80,90,100,110,120,130,140,150,254};
    uint8_t nu8b[16] = {11,201,255,2,51,61,71,81,91,101,111,121,131,141,151,255};
    int16_t ns16[8] = {-500,-129,-128,0,127,128,300,32767};
    uint8_t hqn[48];
    t_hadd_qn(nu8a, nu8b, ns16, hqn);
    if (neon_hash_bytes(1, hqn, sizeof(hqn)) != UINT64_C(0xea9f91fc522426db)) return 40;
    int32_t nia[4] = {10,-20,30,-40}, nib[4] = {2,3,-4,5}, nio[12];
    t_indexed(nia, nib, nfa, nio, nfi);
    if (neon_hash_bytes(neon_hash_bytes(1, nio, sizeof(nio)), nfi, sizeof(nfi)) != UINT64_C(0xd2c068b8387ca2ef)) return 41;
    t_fp_pair(nfa, nfb, nfp);
    if (neon_hash_bytes(1, nfp, sizeof(nfp)) != UINT64_C(0xd39e759d61132937)) return 43;
    int16_t nm1[8] = {16384,-16384,32767,-32768,1000,-2000,12345,-23456};
    int16_t nm2[8] = {16384,16384,32767,-32768,20000,15000,-10000,25000}, nmo[16];
    t_qdmulh(nm1, nm2, nmo);
    if (neon_hash_bytes(1, nmo, sizeof(nmo)) != UINT64_C(0x4ab359d753cb2440)) return 44;

    char *buf = (char *)malloc(256);
    if (!buf) return 17;
    snprintf(buf, 256, "MUSL_AARCH64_OK machine=%s pid=%d sum=%d ts=%lld zstd=%zu libm=%.1f sj=%d\n",
             u.machine, (int)getpid(), parsed_a + parsed_b, (long long)ts.tv_sec, dlen, m, sj_v);
    fputs(buf, stdout);
    fflush(stdout);
    free(buf);
    return 42;
}
EOF

mkdir -p "$out/root/lib"
# shellcheck disable=SC2046
"$zig" cc -target aarch64-linux-musl -O2 -fno-sanitize=undefined -static \
    -Iruntime -Iruntime/third_party/zstd/lib \
    "$out/musl_app.c" $(runtime_sources runtime archive util-sha256) \
    -lm -o "$out/root/musl_a64.elf"

# ---- 2. If given a Linux x86-64 vmia binary, run both musl_a64.elf AND full multi-process/thread/signal closure ----
if [ -n "$vmia_bin" ] && [ "$os" = "Linux" ] && [ "$arch" = "x86_64" ]; then
    set +e
    got=$("$vmia_bin" run --root "$out/root" /musl_a64.elf)
    rc=$?
    set -e
    printf '  vmia run (Linux x86-64 -> AArch64 musl ELF): rc=%d out=%s\n' "$rc" "$got"
    test "$rc" = 42
    printf '%s\n' "$got" | grep -q 'MUSL_AARCH64_OK machine=aarch64 '

    cat >"$out/a64_mini_ld.c" <<'EOF'
#include <stdint.h>

__attribute__((visibility("hidden"))) uint64_t _dl_check_stack(const uint64_t *sp) {
    uint64_t argc = *sp++;
    sp += argc + 1;
    while (*sp++) {}

    uint64_t entry = 0, base = 0, pagesz = 0, vdso = 0;
    const char *plat = 0;
    for (; sp[0] != 0; sp += 2) {
        switch (sp[0]) {
        case 6:  pagesz = sp[1]; break;
        case 7:  base = sp[1]; break;
        case 9:  entry = sp[1]; break;
        case 15: plat = (const char *)(uintptr_t)sp[1]; break;
        case 33: vdso = sp[1]; break;
        }
    }
    if (!entry || !base || pagesz != 4096 || !vdso || !plat ||
        plat[0] != 'a' || plat[1] != 'a' || plat[2] != 'r' || plat[3] != 'c' ||
        plat[4] != 'h' || plat[5] != '6' || plat[6] != '4' || plat[7] != '\0') {
        register long x0 __asm__("x0") = 71;
        register long x8 __asm__("x8") = 94;
        __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    }
    const unsigned char *eh = (const unsigned char *)(uintptr_t)vdso;
    if (eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[18] != 183) {
        register long x0 __asm__("x0") = 72;
        register long x8 __asm__("x8") = 94;
        __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    }
    char msg[10] = {'A','6','4','_','L','D','_','O','K',':'};
    register long x0 __asm__("x0") = 1;
    register const void *x1 __asm__("x1") = msg;
    register unsigned long x2 __asm__("x2") = 10;
    register long x8 __asm__("x8") = 64;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return entry;
}

__asm__(
    ".global _dl_start\n"
    "_dl_start:\n"
    "  mov x0, sp\n"
    "  bl _dl_check_stack\n"
    "  br x0\n"
);
EOF

    cat >"$out/a64_dyn_app.c" <<'EOF'
void _app_start(void) {
    char msg[11] = {'A','6','4','_','D','Y','N','_','O','K','\n'};
    register long x0 __asm__("x0") = 1;
    register const void *x1 __asm__("x1") = msg;
    register unsigned long x2 __asm__("x2") = 11;
    register long x8 __asm__("x8") = 64;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    x0 = 0;
    x8 = 94;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
    __builtin_unreachable();
}
EOF

    cat >"$out/a64_closure.c" <<'EOF'
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

static __thread uint64_t tls_magic = 0x1122334455667788ULL;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_sum = 0;
static _Atomic int g_stop_churn = 0;
static _Atomic int g_detached_done = 0;
static _Atomic int g_usr2_tid = 0;

static uint8_t *g_fault_page = NULL;
static uint8_t g_altstack[65536];
static volatile int g_segv_count = 0;
static volatile int g_on_altstack = 0;
static volatile uintptr_t g_segv_addr = 0;
static volatile uint64_t g_segv_pc = 0;

static void segv_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t sp_now = (uintptr_t)&sig;
    if (sp_now >= (uintptr_t)g_altstack && sp_now < (uintptr_t)(g_altstack + sizeof(g_altstack))) {
        g_on_altstack = 1;
    }
    g_segv_addr = (uintptr_t)si->si_addr;
    g_segv_pc = (uint64_t)uc->uc_mcontext.pc;
    g_segv_count++;
    volatile double scratch = sin(0.5) * cos(0.5) + 123.456;
    (void)scratch;
    if (mprotect(g_fault_page, 4096, PROT_READ | PROT_WRITE) != 0) _exit(91);
}

static void usr2_handler(int sig) {
    (void)sig;
    atomic_store(&g_usr2_tid, (int)syscall(SYS_gettid));
}

static void *churn_mmap_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_stop_churn)) {
        void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(81);
        ((volatile uint64_t *)p)[0] = 0xdeadbeefULL;
        ((volatile uint64_t *)p)[512] = 0xcafebabeULL;
        if (mprotect(p, 4096, PROT_READ) != 0) _exit(82);
        if (((volatile uint64_t *)p)[0] != 0xdeadbeefULL) _exit(83);
        if (munmap(p, 8192) != 0) _exit(84);
    }
    return NULL;
}

static void *detached_worker(void *arg) {
    (void)arg;
    tls_magic = 0x9988776655443322ULL;
    if (tls_magic != 0x9988776655443322ULL) _exit(85);
    atomic_store(&g_detached_done, 1);
    return NULL;
}

static void *compute_worker(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    tls_magic ^= (id * 0x0101010101010101ULL);
    uint64_t expected_tls = 0x1122334455667788ULL ^ (id * 0x0101010101010101ULL);

    if (id == 2) {
        int my_tid = (int)syscall(SYS_gettid);
        syscall(SYS_tgkill, getpid(), my_tid, SIGUSR2);
    }

    uint64_t local = 0;
    for (uint64_t i = 1; i <= 40000; ++i) {
        local += (i * (id + 1)) ^ (i >> 3);
        if ((i & 4095) == 0) {
            pthread_mutex_lock(&g_mtx);
            atomic_fetch_add(&g_sum, 1);
            pthread_mutex_unlock(&g_mtx);
        }
    }
    if (tls_magic != expected_tls) _exit(86);
    return (void *)(uintptr_t)local;
}

int main(void) {
    stack_t ss = {.ss_sp = g_altstack, .ss_size = sizeof(g_altstack), .ss_flags = 0};
    if (sigaltstack(&ss, NULL) != 0) return 10;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 11;

    struct sigaction sa2;
    memset(&sa2, 0, sizeof(sa2));
    sa2.sa_handler = usr2_handler;
    if (sigaction(SIGUSR2, &sa2, NULL) != 0) return 12;

    g_fault_page = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_fault_page == MAP_FAILED) return 13;

    double before_a = 3.141592653589793, before_b = 2.718281828459045;
    volatile double prod_before = before_a * before_b;
    g_fault_page[123] = 0x5a;
    double after_check = before_a * before_b;
    if (g_segv_count != 1 || !g_on_altstack || g_segv_addr != (uintptr_t)&g_fault_page[123] ||
        g_segv_pc == 0 || g_fault_page[123] != 0x5a || fabs(after_check - prod_before) > 1e-15) {
        return 14;
    }
    munmap(g_fault_page, 4096);

    pthread_t det;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&det, &attr, detached_worker, NULL) != 0) return 20;
    pthread_attr_destroy(&attr);

    pthread_t churn;
    if (pthread_create(&churn, NULL, churn_mmap_thread, NULL) != 0) return 21;

    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        if (pthread_create(&th[i], NULL, compute_worker, (void *)(uintptr_t)(i + 1)) != 0) return 22;
    }
    uint64_t total = 0;
    for (int i = 0; i < 4; ++i) {
        void *ret = NULL;
        if (pthread_join(th[i], &ret) != 0) return 23;
        total += (uint64_t)(uintptr_t)ret;
    }
    atomic_store(&g_stop_churn, 1);
    pthread_join(churn, NULL);
    while (!atomic_load(&g_detached_done)) usleep(1000);

    if (tls_magic != 0x1122334455667788ULL) return 24;
    if (atomic_load(&g_usr2_tid) <= getpid()) return 25;

    int pfd[2];
    if (pipe(pfd) != 0) return 30;
    pid_t pid = vfork();
    if (pid < 0) return 31;
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *argv[] = {"/a64_dyn.elf", NULL};
        char *envp[] = {"PATH=/", NULL};
        execve("/a64_dyn.elf", argv, envp);
        _exit(99);
    }
    close(pfd[1]);
    char out_buf[128] = {0};
    size_t used = 0;
    while (used + 1 < sizeof(out_buf)) {
        ssize_t n = read(pfd[0], out_buf + used, sizeof(out_buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pfd[0]);
    out_buf[used] = '\0';
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 32;
    if (used == 0 || strncmp(out_buf, "A64_LD_OK:A64_DYN_OK", 20) != 0) return 33;

    // Red-team 1: LDXR across SVC/signal delivery MUST clear exclusive monitor (CLREX -> STXR returns 1)!
    uint64_t excl_word = 0x1111222233334444ULL;
    uint32_t stxr_status = 0;
    __asm__ volatile(
        "ldxr x9, [%1]\n\t"
        "mov x8, #172\n\t" // SYS_getpid exception boundary -> must CLREX!
        "svc #0\n\t"
        "mov x10, #0x55\n\t"
        "stxr %w0, x10, [%1]\n\t"
        : "=&r"(stxr_status)
        : "r"(&excl_word)
        : "x0", "x8", "x9", "x10", "memory");
    if (stxr_status == 0 || excl_word != 0x1111222233334444ULL) return 34;

    // Red-team 2: True CLONE_VM | CLONE_VFORK shared-memory errno propagation (glibc posix_spawn pattern)
    volatile int shared_vfork_err = 0;
    pid_t vpid = vfork();
    if (vpid < 0) return 35;
    if (vpid == 0) {
        char *bargv[] = {"/no_such_a64_bin", NULL};
        char *benv[] = {NULL};
        execve("/no_such_a64_bin", bargv, benv);
        shared_vfork_err = 2; // ENOENT
        _exit(127);
    }
    if (shared_vfork_err != 2) return 36;
    if (waitpid(vpid, &st, 0) != vpid || !WIFEXITED(st) || WEXITSTATUS(st) != 127) return 37;

    // Red-team 3: Dual-mapped MAP_SHARED (RW + RX) W^X JIT self-modification without mprotect
    int mfd = (int)syscall(SYS_memfd_create, "a64_wx", 0);
    if (mfd >= 0 && ftruncate(mfd, 4096) == 0) {
        uint32_t *rw = (uint32_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        uint32_t *rx = (uint32_t *)mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, mfd, 0);
        close(mfd);
        if (rw == MAP_FAILED || rx == MAP_FAILED) return 38;
        rw[0] = 0x52800de0u; // mov w0, #111
        rw[1] = 0xd65f03c0u; // ret
        int (*jfn)(void) = (int (*)(void))(uintptr_t)rx;
        if (jfn() != 111 || jfn() != 111) return 39;
        rw[0] = 0x52801bc0u; // mov w0, #222 (no syscall before calling rx!)
        if (jfn() != 222) return 40;
        munmap(rw, 4096);
        munmap(rx, 4096);
    }

    printf("CLOSURE_A64_OK segv=%d alt=%d ticks=%llu total=%llu dyn=A64_LD_OK\n",
           g_segv_count, g_on_altstack, (unsigned long long)atomic_load(&g_sum),
           (unsigned long long)total);
    return 0;
}
EOF

    "$zig" cc -target aarch64-linux-musl -O2 -nostdlib -shared -fPIC -Wl,-Bsymbolic -Wl,-e,_dl_start \
        "$out/a64_mini_ld.c" -o "$out/root/lib/a64_mini_ld.so"
    "$zig" cc -target aarch64-linux-musl -O2 -nostdlib -fPIE -pie \
        -Wl,-e,_app_start -Wl,--dynamic-linker=/lib/a64_mini_ld.so \
        "$out/a64_dyn_app.c" "$out/root/lib/a64_mini_ld.so" -o "$out/root/a64_dyn.elf"
    "$zig" cc -target aarch64-linux-musl -O2 -pthread -static \
        "$out/a64_closure.c" -lm -o "$out/root/a64_closure.elf"

    export VMIA_HOME="$out/vmia-home"
    got_c=$("$vmia_bin" run --debug shadow-stats --root "$out/root" /a64_closure.elf 2>"$out/cold.err")
    printf '  vmia run cold (Linux x86-64 -> AArch64 closure): out=%s\n' "$got_c"
    printf '%s\n' "$got_c" | grep -q 'CLOSURE_A64_OK segv=1 alt=1 ticks=36 total=11215130464 dyn=A64_LD_OK'
    grep -q 'loaded=0' "$out/cold.err"

    got_w=$("$vmia_bin" run --debug shadow-stats --root "$out/root" /a64_closure.elf 2>"$out/warm.err")
    printf '  vmia run warm (Linux x86-64 -> AArch64 closure): out=%s\n' "$got_w"
    printf '%s\n' "$got_w" | grep -q 'CLOSURE_A64_OK segv=1 alt=1 ticks=36 total=11215130464 dyn=A64_LD_OK'
    python3 - "$out/cold.err" "$out/warm.err" <<'PYWARM'
import re, sys
c = open(sys.argv[1]).read()
w = open(sys.argv[2]).read()
mc = re.search(r"\[ir-jit-share\] enabled=1 published=(\d+) hits=(\d+).*?loaded=(\d+)", c)
mw = re.search(r"\[ir-jit-share\] enabled=1 published=(\d+) hits=(\d+).*?loaded=(\d+)", w)
assert mc and mw, f"missing stats: cold={c!r} warm={w!r}"
cpub, cld = int(mc.group(1)), int(mc.group(3))
wpub, wld = int(mw.group(1)), int(mw.group(3))
assert cld == 0 and cpub > 20 and wld == cpub and wpub == wld, f"Linux persistent cache mismatch: cold=({cld},{cpub}) warm=({wld},{wpub})"
PYWARM
    printf 'CROSS_AARCH64_ELF_SMOKE_OK\n'
    exit 0
fi

# ---- 3. Standalone x86-64 host execution of the full-musl AArch64 ELF via ir_jit_run ----
if [ "$arch" = "x86_64" ] || { [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; }; then
    x64_flags=""
    x64_run=""
    if [ "$arch" != "x86_64" ]; then
        x64_flags="-arch x86_64"
        x64_run="arch -x86_64"
    fi
    cat >"$out/musl_harness.c" <<'EOF'
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/emit_x86_64.h"
#include "arch/ir/ir_jit.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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

enum { ARENA_SZ = 64u * 1024u * 1024u };

typedef struct {
    uint8_t *mem;
    size_t size;
    uint64_t entry, phdr_va, phent, phnum, brk_cur, mmap_cur;
    char out_buf[1024];
    size_t out_len;
    int exited, exit_code;
} Img;

static int rd(void *ctx, uint64_t a, void *o, size_t n) {
    Img *m = (Img *)ctx;
    if (a > m->size || n > m->size - a) return IR_FAULT_MAPERR;
    memcpy(o, m->mem + a, n);
    return 0;
}
static int wr(void *ctx, uint64_t a, const void *i, size_t n) {
    Img *m = (Img *)ctx;
    if (a > m->size || n > m->size - a) return IR_FAULT_ACCERR;
    memcpy(m->mem + a, i, n);
    return 0;
}
static size_t rcode(void *ctx, uint64_t pc, unsigned char *o, size_t n) {
    Img *m = (Img *)ctx;
    if (pc >= m->size) return 0;
    size_t av = m->size - (size_t)pc;
    if (n > av) n = av;
    memcpy(o, m->mem + pc, n);
    return n;
}
static int lift_a64(IrCodeCopy *code, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = code, .fetch = ir_code_fetch};
    AArch64LiftOptions opt = {.max_insns = 64, .superblock = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
}
static void push64(Img *m, uint64_t *sp, uint64_t v) {
    *sp -= 8;
    memcpy(m->mem + *sp, &v, 8);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, f) != (size_t)fsz) return 4;
    fclose(f);

    Elf64Ehdr eh; memcpy(&eh, raw, sizeof(eh));
    Img img = {0};
    img.mem = (uint8_t *)calloc(1, ARENA_SZ);
    img.size = ARENA_SZ;
    uint64_t base = (eh.e_type == 3) ? 0x400000u : 0u;
    img.entry = base + eh.e_entry;
    img.phent = eh.e_phentsize; img.phnum = eh.e_phnum;
    uint64_t max_end = 0;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph; memcpy(&ph, raw + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof(ph));
        if (ph.p_type == 6) img.phdr_va = base + ph.p_vaddr; // PT_PHDR
        if (ph.p_type != 1) continue;
        uint64_t dst = base + ph.p_vaddr;
        if (dst + ph.p_memsz > img.size) return 5;
        if (ph.p_filesz) memcpy(img.mem + dst, raw + ph.p_offset, (size_t)ph.p_filesz);
        if (ph.p_offset <= eh.e_phoff && eh.e_phoff < ph.p_offset + ph.p_filesz && !img.phdr_va)
            img.phdr_va = dst + (eh.e_phoff - ph.p_offset);
        if (dst + ph.p_memsz > max_end) max_end = dst + ph.p_memsz;
    }
    free(raw);
    img.brk_cur = (max_end + 4095u) & ~UINT64_C(4095);
    img.mmap_cur = (img.brk_cur + 4u * 1024u * 1024u + 4095u) & ~UINT64_C(4095);

    // Build initial Linux AArch64 stack: argc=1, argv[0]="/musl_a64.elf", envp=NULL, auxv
    uint64_t sp = ARENA_SZ - 4096u;
    uint64_t rand_va = sp - 32;
    for (int i = 0; i < 16; ++i) img.mem[rand_va + i] = (uint8_t)(0xa5 + i);
    uint64_t argv0_va = sp - 64;
    strcpy((char *)(img.mem + argv0_va), "/musl_a64.elf");
    sp = (sp - 128) & ~UINT64_C(15);
    // auxv pairs (terminated by AT_NULL=0)
    push64(&img, &sp, 0); push64(&img, &sp, 0);
    push64(&img, &sp, rand_va); push64(&img, &sp, 25); // AT_RANDOM
    push64(&img, &sp, 4096); push64(&img, &sp, 6);     // AT_PAGESZ
    push64(&img, &sp, img.phnum); push64(&img, &sp, 5);// AT_PHNUM
    push64(&img, &sp, img.phent); push64(&img, &sp, 4);// AT_PHENT
    push64(&img, &sp, img.phdr_va); push64(&img, &sp, 3); // AT_PHDR
    push64(&img, &sp, 0); // envp NULL
    push64(&img, &sp, 0); // argv NULL
    push64(&img, &sp, argv0_va); // argv[0]
    push64(&img, &sp, 1); // argc=1

    AArch64CpuState st; aarch64_cpu_state_init(&st, NULL);
    st.pc = img.entry; st.sp = sp;

    uint8_t *jbuf = (uint8_t *)mmap(NULL, 4u * 1024u * 1024u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    IrJit jit;
    if (ir_jit_init(&jit, ir_x64_emit_jit, jbuf, 4u * 1024u * 1024u, NULL, 12) != 0) return 6;
    ir_jit_enable_fast(&jit, NULL, NULL);
    _Atomic uint64_t gen = 1;
    IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = rd, .write = wr};
    IrCacheHost host = {.ctx = &img, .guest = &aarch64_ir_guest, .read_code = rcode, .lift = lift_a64, .generation = &gen, .owner = 1};

    while (!img.exited) {
        IrExit ex; uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 100000, &ran, &ex) != 0) return 7;
        if (ex.kind == IR_EXIT_JUMP) continue;
        if (ex.kind != IR_EXIT_SYSCALL) {
            fprintf(stderr, "musl AArch64 trap/fault: kind=%u trap=%u fault=%u pc=0x%llx addr=0x%llx\n",
                    ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
            return 8;
        }
        uint64_t nr = st.x[8], a0 = st.x[0], a1 = st.x[1], a2 = st.x[2];
        if (nr == 96) { st.x[0] = 1000; } // set_tid_address
        else if (nr == 172) { st.x[0] = 1000; } // getpid
        else if (nr == 214) { // brk
            if (a0 >= img.brk_cur && a0 < img.mmap_cur) img.brk_cur = a0;
            st.x[0] = img.brk_cur;
        } else if (nr == 222) { // mmap
            uint64_t len = (a1 + 4095u) & ~UINT64_C(4095);
            if (img.mmap_cur + len >= ARENA_SZ - 1024u * 1024u) {
                st.x[0] = (uint64_t)-12LL; // -ENOMEM
            } else {
                uint64_t res = img.mmap_cur;
                img.mmap_cur += len;
                st.x[0] = res;
            }
        } else if (nr == 215 || nr == 226 || nr == 233) { // munmap / mprotect / madvise
            st.x[0] = 0;
        } else if (nr == 113) { // clock_gettime
            uint64_t ts[2] = {12345, 67890};
            if (a1 + 16 <= img.size) memcpy(img.mem + a1, ts, 16);
            st.x[0] = 0;
        } else if (nr == 29) { st.x[0] = (uint64_t)-25LL; } // ioctl -> -ENOTTY
        else if (nr == 160) { // uname
            memset(img.mem + a0, 0, 390);
            strcpy((char *)(img.mem + a0 + 0), "Linux");
            strcpy((char *)(img.mem + a0 + 65), "vmia");
            strcpy((char *)(img.mem + a0 + 130), "6.6.0");
            strcpy((char *)(img.mem + a0 + 195), "#1 SMP");
            strcpy((char *)(img.mem + a0 + 260), "aarch64");
            st.x[0] = 0;
        } else if (nr == 64 && a0 == 1) { // write
            if (a1 + a2 <= img.size && img.out_len + a2 < sizeof(img.out_buf)) {
                memcpy(img.out_buf + img.out_len, img.mem + a1, (size_t)a2);
                img.out_len += (size_t)a2; img.out_buf[img.out_len] = '\0';
            }
            st.x[0] = a2;
        } else if (nr == 66 && a0 == 1) { // writev
            uint64_t total = 0;
            for (uint64_t i = 0; i < a2; ++i) {
                uint64_t iov[2]; memcpy(iov, img.mem + a1 + i * 16, 16);
                if (iov[0] + iov[1] <= img.size && img.out_len + iov[1] < sizeof(img.out_buf)) {
                    memcpy(img.out_buf + img.out_len, img.mem + iov[0], (size_t)iov[1]);
                    img.out_len += (size_t)iov[1]; img.out_buf[img.out_len] = '\0';
                }
                total += iov[1];
            }
            st.x[0] = total;
        } else if (nr == 94 || nr == 93) { // exit_group / exit
            img.exited = 1; img.exit_code = (int)(a0 & 0xffu);
        } else {
            st.x[0] = (uint64_t)-38LL; // -ENOSYS
        }
    }
    size_t n = strlen(img.out_buf);
    while (n > 0 && (img.out_buf[n - 1] == '\n' || img.out_buf[n - 1] == '\r')) img.out_buf[--n] = '\0';
    printf("  x86-64 IR JIT -> full musl AArch64 ELF: rc=%d out=\"%s\" (jit_blocks=%llu exec=%llu fallback=%llu)\n",
           img.exit_code, img.out_buf, (unsigned long long)jit.stats.jit_compiled,
           (unsigned long long)jit.stats.jit_executed, (unsigned long long)jit.stats.interp_fallbacks);
    int ok = (img.exit_code == 42 && jit.stats.interp_fallbacks == 0 &&
              strstr(img.out_buf, "MUSL_AARCH64_OK machine=aarch64 pid=1000 sum=-4444 ts=12345 zstd=7040 libm=39.5 sj=77") != NULL);

    // Verify unimplemented AdvSIMD opcodes trap with IR_TRAP_UNIMPLEMENTED (never silent NO-OP!)
    if (ok) {
        uint64_t trap_pc = 0x200000u;
        uint32_t bad_simd = 0x4e20e800u; // unimplemented AdvSIMD encoding
        memcpy(img.mem + trap_pc, &bad_simd, 4);
        aarch64_cpu_state_init(&st, NULL);
        st.pc = trap_pc;
        IrExit tex; uint64_t tran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 10, &tran, &tex) != 0 ||
            tex.kind != IR_EXIT_TRAP || tex.trap != IR_TRAP_UNIMPLEMENTED || tex.info != bad_simd) {
            fprintf(stderr, "FAIL: unimplemented SIMD did not trap: kind=%u trap=%u info=0x%llx\n",
                    tex.kind, tex.trap, (unsigned long long)tex.info);
            ok = 0;
        }
    }

    // Verify AArch64 IR_EXIT_FAULT -> aarch64_cpu_exit (SIGSEGV=11, SEGV_MAPERR=1, addr) + GuestContext save/load roundtrip!
    if (ok) {
        uint64_t fault_pc = 0x200100u;
        uint32_t ldr_x2_from_x1 = 0xf9400022u; // ldr x2, [x1]
        memcpy(img.mem + fault_pc, &ldr_x2_from_x1, 4);
        aarch64_cpu_state_init(&st, NULL);
        st.pc = fault_pc;
        st.sp = 0x1ff000u;
        st.x[1] = ARENA_SZ + 0x1234u; // out-of-bounds -> IR_EXIT_FAULT (IR_FAULT_MAPERR)
        for (int i = 0; i < 32; ++i) st.vreg[i][0] = (unsigned char)(0xa0u + (unsigned)i);
        IrExit fex; uint64_t fran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 10, &fran, &fex) != 0 ||
            fex.kind != IR_EXIT_FAULT || aarch64_cpu_exit(&st, &fex) != AARCH64_EXIT_TRAP ||
            st.exit_info[0] != 11 || st.exit_info[1] != 1 || st.exit_info[2] != ARENA_SZ + 0x1234u) {
            fprintf(stderr, "FAIL: AArch64 fault classification mismatch: kind=%u sig=%llu code=%llu addr=%#llx\n",
                    fex.kind, (unsigned long long)st.exit_info[0], (unsigned long long)st.exit_info[1],
                    (unsigned long long)st.exit_info[2]);
            ok = 0;
        } else {
            unsigned char vbuf[32][16];
            GuestContext saved = {.v = vbuf};
            aarch64_cpu_state_save(&st, &saved);
            // Simulate signal handler fixing X1 to a valid mapped address and returning via rt_sigreturn:
            uint64_t valid_slot = 0x200200u, magic = UINT64_C(0xfeedfacecafebabe);
            memcpy(img.mem + valid_slot, &magic, 8);
            saved.x[1] = valid_slot;
            memset(&st, 0, sizeof(st));
            aarch64_cpu_state_load(&st, &saved);
            uint32_t ret_insn = 0xd65f03c0u; // ret
            memcpy(img.mem + fault_pc + 4, &ret_insn, 4);
            st.x[30] = 0x200300u;
            uint32_t svc_exit = 0xd4000001u; // svc #0
            memcpy(img.mem + 0x200300u, &svc_exit, 4);
            ir_jit_flush(&jit);
            if (ir_jit_run(&jit, &host, &st, &mem, 10, &fran, &fex) != 0 ||
                fex.kind != IR_EXIT_SYSCALL || st.x[2] != magic ||
                st.vreg[17][0] != (unsigned char)(0xa0u + 17u)) {
                fprintf(stderr, "FAIL: AArch64 fault resume after context load failed: kind=%u x2=%#llx v17=%#x\n",
                        fex.kind, (unsigned long long)st.x[2], (unsigned)st.vreg[17][0]);
                ok = 0;
            }
        }
    }

    // Verify AArch64 LDXR -> exception/context reload (aarch64_cpu_state_load) -> STXR MUST FAIL (CLREX)!
    if (ok) {
        uint64_t excl_pc = 0x200400u, excl_slot = 0x200500u;
        uint64_t init_v = UINT64_C(0x1122334455667788);
        memcpy(img.mem + excl_slot, &init_v, 8);
        uint32_t code_clrex[4] = {
            0xc85f7c22u, // ldxr x2, [x1]
            0xd4000001u, // svc #0  (exception exit between LDXR and STXR!)
            0xc8047c23u, // stxr w4, x3, [x1]
            0xd4000001u, // svc #0
        };
        memcpy(img.mem + excl_pc, code_clrex, sizeof(code_clrex));
        aarch64_cpu_state_init(&st, NULL);
        st.pc = excl_pc;
        st.x[1] = excl_slot;
        st.x[3] = UINT64_C(0xdeadbeefcafebabe);
        st.x[4] = 0x77u;
        ir_jit_flush(&jit);
        IrExit cex; uint64_t cran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 10, &cran, &cex) != 0 ||
            cex.kind != IR_EXIT_SYSCALL || st.x[2] != init_v) {
            fprintf(stderr, "FAIL: LDXR pre-SVC failed\n");
            ok = 0;
        } else {
            // Simulate signal/syscall context save & reload across exception return:
            unsigned char vbuf[32][16];
            GuestContext saved = {.v = vbuf};
            aarch64_cpu_state_save(&st, &saved);
            aarch64_cpu_state_load(&st, &saved);
            if (st.excl_size != 0) {
                fprintf(stderr, "FAIL: aarch64_cpu_state_load did not clear excl_size (%u)\n", st.excl_size);
                ok = 0;
            }
            if (ir_jit_run(&jit, &host, &st, &mem, 10, &cran, &cex) != 0 ||
                cex.kind != IR_EXIT_SYSCALL || st.x[4] != 1u) {
                fprintf(stderr, "FAIL: STXR after exception/context reload spuriously succeeded (w4=%llu)\n",
                        (unsigned long long)st.x[4]);
                ok = 0;
            }
            uint64_t after_v = 0;
            memcpy(&after_v, img.mem + excl_slot, 8);
            if (after_v != init_v) {
                fprintf(stderr, "FAIL: STXR modified memory after CLREX (%#llx)\n", (unsigned long long)after_v);
                ok = 0;
            }
        }
        // Also verify explicit CLREX instruction + 128-bit LDXP/STXP reservation enforcement & ir_check!
        if (ok) {
            uint64_t p_pc = 0x200440u, p_slot = 0x200520u;
            uint64_t p_init[2] = {UINT64_C(0x1111222233334444), UINT64_C(0x5555666677778888)};
            memcpy(img.mem + p_slot, p_init, 16);
            uint32_t code_pair[9] = {
                0xc87f2822u, // ldxp x2, x10, [x1]
                0xd5033f5fu, // clrex
                0xc8242c23u, // stxp w4, x3, x11, [x1]   (MUST FAIL: w4=1, memory untouched)
                0xc87f2822u, // ldxp x2, x10, [x1]
                0xc8252c23u, // stxp w5, x3, x11, [x1]   (MUST SUCCEED: w5=0, memory updated)
                0x885f7c26u, // ldxr w6, [x1]
                0xd5033f5fu, // clrex
                0x88077c28u, // stxr w7, w8, [x1]        (MUST FAIL: w7=1, memory untouched)
                0xd4000001u, // svc #0
            };
            memcpy(img.mem + p_pc, code_pair, sizeof(code_pair));
            IrBlock chk_b;
            ir_block_init(&chk_b, &aarch64_ir_guest);
            IrCodeCopy chk_code;
            ir_code_copy_start(&chk_code, &img, rcode, NULL);
            lift_a64(&chk_code, &chk_b, p_pc);
            char why[128] = {0};
            if (ir_check(&chk_b, why, sizeof(why)) != 0) {
                fprintf(stderr, "FAIL: CLREX/LDXP/STXP block failed ir_check: %s\n", why);
                ok = 0;
            }
            ir_block_destroy(&chk_b);
            aarch64_cpu_state_init(&st, NULL);
            st.pc = p_pc;
            st.x[1] = p_slot;
            st.x[3] = UINT64_C(0xaaaabbbbccccdddd);
            st.x[11] = UINT64_C(0xeeeeffff00001111);
            st.x[8] = 0xdeadbeefu;
            ir_jit_flush(&jit);
            if (ok && (ir_jit_run(&jit, &host, &st, &mem, 10, &cran, &cex) != 0 ||
                       cex.kind != IR_EXIT_SYSCALL || st.x[4] != 1u || st.x[5] != 0u || st.x[7] != 1u)) {
                fprintf(stderr, "FAIL: CLREX/STXP/STXR status mismatch: w4=%llu w5=%llu w7=%llu\n",
                        (unsigned long long)st.x[4], (unsigned long long)st.x[5], (unsigned long long)st.x[7]);
                ok = 0;
            }
            uint64_t p_after[2] = {0, 0};
            memcpy(p_after, img.mem + p_slot, 16);
            if (ok && (p_after[0] != UINT64_C(0xaaaabbbbccccdddd) || p_after[1] != UINT64_C(0xeeeeffff00001111))) {
                fprintf(stderr, "FAIL: STXP/CLREX memory mismatch: %#llx %#llx\n",
                        (unsigned long long)p_after[0], (unsigned long long)p_after[1]);
                ok = 0;
            }
        }
    }

    // Verify AArch64 instruction fetch fault (unmapped PC) -> IR_TRAP_FETCH -> SIGSEGV (11, SEGV_MAPERR=1)!
    if (ok) {
        uint64_t bad_pc = ARENA_SZ + 0x4000u;
        aarch64_cpu_state_init(&st, NULL);
        st.pc = bad_pc;
        ir_jit_flush(&jit);
        IrExit ifex; uint64_t ifran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 10, &ifran, &ifex) != 0 ||
            ifex.kind != IR_EXIT_TRAP || ifex.trap != IR_TRAP_FETCH ||
            aarch64_cpu_exit(&st, &ifex) != AARCH64_EXIT_TRAP ||
            st.exit_info[0] != 11 || st.exit_info[1] != 1 || st.exit_info[2] != bad_pc) {
            fprintf(stderr, "FAIL: AArch64 unmapped PC fetch did not raise SIGSEGV/SEGV_MAPERR (kind=%u trap=%u sig=%llu code=%llu)\n",
                    ifex.kind, ifex.trap, (unsigned long long)st.exit_info[0], (unsigned long long)st.exit_info[1]);
            ok = 0;
        }
    }

    ir_jit_destroy(&jit);
    munmap(jbuf, 4u * 1024u * 1024u);
    free(img.mem);
    return ok ? 0 : 9;
}
EOF
    # shellcheck disable=SC2046,SC2086
    ${CC:-cc} -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
        $x64_flags -Iruntime -Iruntime/host/posix \
        "$out/musl_harness.c" \
        $(runtime_sources runtime ir ir-emit-x86_64 ir-aarch64 softfloat3) \
        -lm -o "$out/musl_harness"
    # shellcheck disable=SC2086
    $x64_run "$out/musl_harness" "$out/root/musl_a64.elf"
fi

printf 'CROSS_AARCH64_ELF_SMOKE_OK\n'
