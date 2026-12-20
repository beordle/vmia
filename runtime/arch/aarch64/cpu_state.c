// The AArch64 guest's state and IR helpers (cpu_state.h).

#include "cpu_state.h"

#include <math.h>
#include <string.h>

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[31] = {
        "x0",  "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",  "x8",  "x9",  "x10",
        "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",
        "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29", "x30",
    };
    static const char *const vnames[32] = {
        "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",  "v8",  "v9",  "v10",
        "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21",
        "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
    };
    if (offset - AARCH64_SLOT_X(0) < 31u * 8u && (offset - AARCH64_SLOT_X(0)) % 8u == 0)
        return gpr[(offset - AARCH64_SLOT_X(0)) / 8u];
    if (offset >= AARCH64_SLOT_VREG(0) && offset < AARCH64_SLOT_VREG(32) &&
        (offset - AARCH64_SLOT_VREG(0)) % 16u == 0)
        return vnames[(offset - AARCH64_SLOT_VREG(0)) / 16u];
    switch (offset) {
    case AARCH64_SLOT_SP: return "sp";
    case AARCH64_SLOT_PC: return "pc";
    case AARCH64_SLOT_N: return "n";
    case AARCH64_SLOT_Z: return "z";
    case AARCH64_SLOT_C: return "c";
    case AARCH64_SLOT_V: return "v";
    case AARCH64_SLOT_TPIDR: return "tpidr_el0";
    case AARCH64_SLOT_FPCR: return "fpcr";
    case AARCH64_SLOT_FPSR: return "fpsr";
    case AARCH64_SLOT_EXCL_ADDR: return "excl_addr";
    case AARCH64_SLOT_EXCL_SIZE: return "excl_size";
    case AARCH64_SLOT_SCRATCH: return "scratch";
    default: return NULL;
    }
}

// ---- IR helpers -----------------------------------------------------------------------------------

// MRS of system registers (CNTVCT_EL0, CNTFRQ_EL0, CTR_EL0, DCZID_EL0, ID_AA64*).
static uint64_t helper_mrs(void *state, uint64_t sysreg, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    const AArch64CpuState *s = state;
    switch ((uint32_t)sysreg) {
    case 0xdf01: // CNTVCT_EL0 (op0=3 op1=3 CRn=14 CRm=0 op2=2 -> enc bits [20:5])
    case 0xdf02: // CNTVCT_EL0 (standard encoding 0x5f02 / 0xdf02)
    case 0x5f02:
        return (s->env && s->env->cntvct) ? s->env->cntvct(s->env->ctx) : 0;
    case 0x5f00: // CNTFRQ_EL0
    case 0xdf00:
        return (s->env && s->env->cntfrq) ? s->env->cntfrq : UINT64_C(1000000000);
    case 0x5801: // CTR_EL0: 64-byte I/D cache lines, DIC=0, IDC=0
    case 0xd801:
        return UINT64_C(0x84448004);
    case 0x5807: // DCZID_EL0: BS=4 (64-byte DC ZVA block), DZP=0
    case 0xd807:
        return 4;
    default:
        return 0;
    }
}

static inline double u64_to_f64(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}
static inline uint64_t f64_to_u64(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}
static inline float u32_to_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static inline uint32_t f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

// Scalar FP helper: `a` holds the raw 32-bit instruction word; reads/writes `s->vreg`, `s->x`, `s->n/z/c/v`.
static uint64_t helper_fp_op(void *state, uint64_t insn64, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    AArch64CpuState *s = state;
    uint32_t insn = (uint32_t)insn64;
    unsigned rd = insn & 31u;
    unsigned rn = (insn >> 5) & 31u;
    unsigned rm = (insn >> 16) & 31u;
    unsigned ra = (insn >> 10) & 31u;
    unsigned ftype = (insn >> 22) & 3u; // 0=S (f32), 1=D (f64)

    // Floating-point data-processing (2 source): FMAX(4), FMIN(5), FMAXNM(6), FMINNM(7), FNMUL(8)
    if ((insn & 0x5f200c00u) == 0x1e200800u && ftype <= 1) {
        unsigned op = (insn >> 12) & 0xfu;
        if (op < 4 || op > 8) return 1;
        if (ftype == 0) {
            uint32_t un, um;
            memcpy(&un, s->vreg[rn], 4);
            memcpy(&um, s->vreg[rm], 4);
            float a = u32_to_f32(un), bv = u32_to_f32(um), r = 0.0f;
            if (op == 8) r = -(a * bv); // FNMUL
            else if (op == 4 || op == 5) { // FMAX / FMIN
                if (isnan(a)) r = a;
                else if (isnan(bv)) r = bv;
                else if (a == 0.0f && bv == 0.0f) r = (op == 4) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 4) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            } else if (op == 6 || op == 7) { // FMAXNM / FMINNM
                if (isnan(a) && isnan(bv)) r = a;
                else if (isnan(a)) r = bv;
                else if (isnan(bv)) r = a;
                else if (a == 0.0f && bv == 0.0f) r = (op == 6) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 6) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            }
            uint32_t ur = f32_to_u32(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 4);
        } else {
            uint64_t un, um;
            memcpy(&un, s->vreg[rn], 8);
            memcpy(&um, s->vreg[rm], 8);
            double a = u64_to_f64(un), bv = u64_to_f64(um), r = 0.0;
            if (op == 8) r = -(a * bv);
            else if (op == 4 || op == 5) {
                if (isnan(a)) r = a;
                else if (isnan(bv)) r = bv;
                else if (a == 0.0 && bv == 0.0) r = (op == 4) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 4) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            } else if (op == 6 || op == 7) {
                if (isnan(a) && isnan(bv)) r = a;
                else if (isnan(a)) r = bv;
                else if (isnan(bv)) r = a;
                else if (a == 0.0 && bv == 0.0) r = (op == 6) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 6) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            }
            uint64_t ur = f64_to_u64(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 8);
        }
        return 0;
    }

    // Floating-point data-processing (3 source): FMADD/FMSUB/FNMADD/FNMSUB
    if ((insn & 0x1f000000u) == 0x1f000000u && ftype <= 1) {
        unsigned o1 = (insn >> 21) & 1u;
        unsigned o0 = (insn >> 15) & 1u;
        if (ftype == 0) {
            uint32_t un, um, ua;
            memcpy(&un, s->vreg[rn], 4);
            memcpy(&um, s->vreg[rm], 4);
            memcpy(&ua, s->vreg[ra], 4);
            float fn = u32_to_f32(un), fm = u32_to_f32(um), fa = u32_to_f32(ua);
            float res = o1 ? (o0 ? fmaf(fn, fm, -fa) : -fmaf(fn, fm, fa))
                           : (o0 ? fmaf(-fn, fm, fa) : fmaf(fn, fm, fa));
            uint32_t ur = f32_to_u32(res);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 4);
        } else if (ftype == 1) {
            uint64_t un, um, ua;
            memcpy(&un, s->vreg[rn], 8);
            memcpy(&um, s->vreg[rm], 8);
            memcpy(&ua, s->vreg[ra], 8);
            double fn = u64_to_f64(un), fm = u64_to_f64(um), fa = u64_to_f64(ua);
            double res = o1 ? (o0 ? fma(fn, fm, -fa) : -fma(fn, fm, fa))
                            : (o0 ? fma(-fn, fm, fa) : fma(fn, fm, fa));
            uint64_t ur = f64_to_u64(res);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 8);
        }
        return 0;
    }

    // Floating-point data-processing (1 source): FRINT* (N, P, M, Z, A, X, I)
    if ((insn & 0x5f207c00u) == 0x1e204000u) {
        unsigned opcode = (insn >> 15) & 0x3fu;
        if (ftype == 0) {
            uint32_t un;
            memcpy(&un, s->vreg[rn], 4);
            float x = u32_to_f32(un), r;
            switch (opcode) {
            case 8: r = rintf(x); break;       // FRINTN
            case 9: r = ceilf(x); break;       // FRINTP
            case 10: r = floorf(x); break;     // FRINTM
            case 11: r = truncf(x); break;     // FRINTZ
            case 12: r = roundf(x); break;     // FRINTA
            case 14: r = nearbyintf(x); break; // FRINTX
            case 15: r = nearbyintf(x); break; // FRINTI
            default: return 1;
            }
            uint32_t ur = f32_to_u32(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 4);
        } else if (ftype == 1) {
            uint64_t un;
            memcpy(&un, s->vreg[rn], 8);
            double x = u64_to_f64(un), r;
            switch (opcode) {
            case 8: r = rint(x); break;
            case 9: r = ceil(x); break;
            case 10: r = floor(x); break;
            case 11: r = trunc(x); break;
            case 12: r = round(x); break;
            case 14: r = nearbyint(x); break;
            case 15: r = nearbyint(x); break;
            default: return 1;
            }
            uint64_t ur = f64_to_u64(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &ur, 8);
        } else {
            return 1;
        }
        return 0;
    }

    // Conversion between floating-point and integer (UCVTF / FCVTZU / FCVTNS / FCVTNU / FCVTMS / FCVTPS / FCVTAS / FCVTAU)
    if ((insn & 0x5f20fc00u) == 0x1e200000u && ftype <= 1) {
        unsigned sf = (insn >> 31) & 1u;
        unsigned rmode = (insn >> 19) & 3u;
        unsigned opcode = (insn >> 16) & 7u;
        if (opcode == 2 || opcode == 3) {
            // SCVTF (opcode=2) / UCVTF (opcode=3)
            uint64_t iv = (rn == 31) ? 0 : s->x[rn];
            if (!sf) iv = (uint32_t)iv;
            if (ftype == 0) {
                float r = (opcode == 2) ? (sf ? (float)(int64_t)iv : (float)(int32_t)iv)
                                        : (sf ? (float)iv : (float)(uint32_t)iv);
                uint32_t ur = f32_to_u32(r);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &ur, 4);
            } else if (ftype == 1) {
                double r = (opcode == 2) ? (sf ? (double)(int64_t)iv : (double)(int32_t)iv)
                                         : (sf ? (double)iv : (double)(uint32_t)iv);
                uint64_t ur = f64_to_u64(r);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &ur, 8);
            }
            return 0;
        }
        if (opcode == 0 || opcode == 1 || (rmode == 0 && (opcode == 4 || opcode == 5))) {
            // FCVT{N,P,M,Z,A}{S,U}
            double x = 0.0;
            if (ftype == 0) {
                uint32_t un;
                memcpy(&un, s->vreg[rn], 4);
                x = (double)u32_to_f32(un);
            } else if (ftype == 1) {
                uint64_t un;
                memcpy(&un, s->vreg[rn], 8);
                x = u64_to_f64(un);
            }
            if (isnan(x)) {
                if (rd != 31) s->x[rd] = 0;
                return 0;
            }
            if (opcode >= 4) x = round(x);
            else if (rmode == 0) x = rint(x);
            else if (rmode == 1) x = ceil(x);
            else if (rmode == 2) x = floor(x);
            else x = trunc(x);
            uint64_t out = 0;
            if (opcode == 0 || opcode == 4) { // signed
                if (sf) {
                    if (x >= 9223372036854775808.0) out = (uint64_t)INT64_MAX;
                    else if (x < -9223372036854775808.0) out = (uint64_t)INT64_MIN;
                    else out = (uint64_t)(int64_t)x;
                } else {
                    if (x >= 2147483648.0) out = (uint32_t)INT32_MAX;
                    else if (x < -2147483648.0) out = (uint32_t)INT32_MIN;
                    else out = (uint32_t)(int32_t)x;
                }
            } else { // unsigned
                if (sf) {
                    if (x <= 0.0) out = 0;
                    else if (x >= 18446744073709551616.0) out = UINT64_MAX;
                    else out = (uint64_t)x;
                } else {
                    if (x <= 0.0) out = 0;
                    else if (x >= 4294967296.0) out = UINT32_MAX;
                    else out = (uint32_t)x;
                }
            }
            if (rd != 31) s->x[rd] = out;
            return 0;
        }
    }
    return 1;
}

// AdvSIMD / NEON helper: handles vector ops used by musl, busybox, and clang/gcc auto-vectorization.
static uint64_t helper_simd_op(void *state, uint64_t insn64, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    AArch64CpuState *s = state;
    uint32_t insn = (uint32_t)insn64;
    unsigned rd = insn & 31u;
    unsigned rn = (insn >> 5) & 31u;
    unsigned rm = (insn >> 16) & 31u;
    unsigned q = (insn >> 30) & 1u;
    unsigned nbytes = q ? 16u : 8u;
    unsigned size = (insn >> 22) & 3u;
    unsigned char dst[16];
    memset(dst, 0, sizeof dst);

    // AdvSIMD copy: DUP (general), DUP (element), INS (general), INS (element), UMOV, SMOV
    if ((insn & 0x9fe08400u) == 0x0e000400u) {
        unsigned op = (insn >> 29) & 1u;
        unsigned imm5 = (insn >> 16) & 0x1fu;
        unsigned imm4 = (insn >> 11) & 0xfu;
        unsigned tz = 0;
        while (tz < 4 && !((imm5 >> tz) & 1u)) ++tz;
        unsigned esize = 1u << tz; // 1, 2, 4, 8
        unsigned idx = imm5 >> (tz + 1u);
        if (op == 0) {
            if (imm4 == 0) { // DUP Vd, Vn.Ts[idx]
                for (unsigned i = 0; i < nbytes; i += esize)
                    memcpy(dst + i, s->vreg[rn] + idx * esize, esize);
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            if (imm4 == 1) { // DUP Vd, Rn
                uint64_t v = (rn == 31) ? 0 : s->x[rn];
                for (unsigned i = 0; i < nbytes; i += esize) memcpy(dst + i, &v, esize);
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            if (imm4 == 3) { // INS Vd.Ts[idx], Rn
                uint64_t v = (rn == 31) ? 0 : s->x[rn];
                memcpy(s->vreg[rd] + idx * esize, &v, esize);
                return 0;
            }
            if (imm4 == 5 || imm4 == 7) { // SMOV (5) / UMOV (7)
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + idx * esize, esize);
                if (imm4 == 5) {
                    if (esize == 1) v = (uint64_t)(int64_t)(int8_t)v;
                    else if (esize == 2) v = (uint64_t)(int64_t)(int16_t)v;
                    else if (esize == 4) v = (uint64_t)(int64_t)(int32_t)v;
                    if (!q) v = (uint32_t)v;
                }
                if (rd != 31) s->x[rd] = v;
                return 0;
            }
        } else {
            // INS Vd.Ts[dst_idx], Vn.Ts[src_idx]
            unsigned src_idx = imm4 >> tz;
            memcpy(s->vreg[rd] + idx * esize, s->vreg[rn] + src_idx * esize, esize);
            return 0;
        }
    }

    // AdvSIMD modified immediate: MOVI / MVNI / ORR / BIC (vector)
    if ((insn & 0x9ff80400u) == 0x0f000400u) {
        unsigned op = (insn >> 29) & 1u;
        unsigned cmode = (insn >> 12) & 0xfu;
        uint64_t abc = (insn >> 16) & 7u;
        uint64_t defgh = (insn >> 5) & 0x1fu;
        uint64_t imm8 = (abc << 5) | defgh;
        uint64_t pat = 0;
        if (cmode == 0xe && op == 0) { // MOVI 8-bit
            for (unsigned i = 0; i < 8; ++i) pat |= imm8 << (8u * i);
        } else if (cmode == 0xe && op == 1) { // MOVI 64-bit bytemask
            for (unsigned i = 0; i < 8; ++i)
                if ((imm8 >> i) & 1u) pat |= UINT64_C(0xff) << (8u * i);
        } else if ((cmode & 0x9u) == 0x0u) { // MOVI/MVNI 32-bit shifted
            unsigned shift = ((cmode >> 1) & 3u) * 8u;
            uint32_t v32 = (uint32_t)(imm8 << shift);
            if (op) v32 = ~v32;
            pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
        } else if ((cmode & 0xdu) == 0x8u) { // MOVI/MVNI 16-bit shifted
            unsigned shift = ((cmode >> 1) & 1u) * 8u;
            uint16_t v16 = (uint16_t)(imm8 << shift);
            if (op) v16 = (uint16_t)~v16;
            pat = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
        } else if (cmode == 0xc || cmode == 0xd) { // MOVI/MVNI 32-bit shifting ones
            uint32_t v32 = (cmode == 0xc) ? (uint32_t)((imm8 << 8) | 0xffu) : (uint32_t)((imm8 << 16) | 0xffffu);
            if (op) v32 = ~v32;
            pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
        } else if (cmode == 0xf) { // FMOV (vector, immediate): op=0 -> F32, op=1 -> F64
            uint64_t sgn = (imm8 >> 7) & 1u;
            uint64_t b6 = (imm8 >> 6) & 1u;
            uint64_t exp_lo = (imm8 >> 4) & 3u;
            uint64_t frac = imm8 & 0xfu;
            if (!op) {
                uint32_t v32 = (uint32_t)((sgn << 31) | ((b6 ^ 1u) << 30) | (b6 ? (0x1fu << 25) : 0u) |
                                          (exp_lo << 23) | (frac << 19));
                pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
            } else {
                pat = (sgn << 63) | ((b6 ^ 1u) << 62) | (b6 ? (UINT64_C(0xff) << 54) : 0u) |
                      (exp_lo << 52) | (frac << 48);
            }
        } else {
            // ORR / BIC immediate
            unsigned is_bic = op;
            uint64_t cur[2];
            memcpy(cur, s->vreg[rd], 16);
            if ((cmode & 0x9u) == 0x1u) {
                unsigned shift = ((cmode >> 1) & 3u) * 8u;
                uint32_t v32 = (uint32_t)(imm8 << shift);
                pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
            } else {
                unsigned shift = ((cmode >> 1) & 1u) * 8u;
                uint16_t v16 = (uint16_t)(imm8 << shift);
                pat = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
            }
            cur[0] = is_bic ? (cur[0] & ~pat) : (cur[0] | pat);
            cur[1] = q ? (is_bic ? (cur[1] & ~pat) : (cur[1] | pat)) : 0;
            memcpy(s->vreg[rd], cur, 16);
            return 0;
        }
        memcpy(dst, &pat, 8);
        if (q) memcpy(dst + 8, &pat, 8);
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD three different (widening): SADDL/UADDL(0), SADDW/UADDW(1), SSUBL/USUBL(2), SSUBW/USUBW(3),
    // SMLAL/UMLAL(8), SMLSL/UMLSL(10), SMULL/UMULL(12). Q=1 reads upper 64 bits (*2 variants).
    if ((insn & 0x9f200c00u) == 0x0e200000u && size <= 2) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0xfu;
        if (!(opcode == 0 || opcode == 1 || opcode == 2 || opcode == 3 ||
              opcode == 8 || opcode == 10 || opcode == 12)) return 1;
        unsigned sesize = 1u << size;  // 1, 2, 4
        unsigned desize = sesize * 2u; // 2, 4, 8
        unsigned lanes = 8u / sesize;  // 8, 4, 2
        unsigned hi = q ? 8u : 0u;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = 0, bv = 0, dv = 0, r = 0;
            memcpy(&bv, s->vreg[rm] + hi + i * sesize, sesize);
            if (opcode == 1 || opcode == 3) { // SADDW/UADDW, SSUBW/USUBW: Vn is wide
                memcpy(&a, s->vreg[rn] + i * desize, desize);
            } else {
                memcpy(&a, s->vreg[rn] + hi + i * sesize, sesize);
            }
            if (!u) {
                if (opcode != 1 && opcode != 3)
                    a = (uint64_t)(sesize == 1 ? (int64_t)(int8_t)a : sesize == 2 ? (int64_t)(int16_t)a : (int64_t)(int32_t)a);
                bv = (uint64_t)(sesize == 1 ? (int64_t)(int8_t)bv : sesize == 2 ? (int64_t)(int16_t)bv : (int64_t)(int32_t)bv);
            }
            if (opcode == 0 || opcode == 1) r = a + bv;
            else if (opcode == 2 || opcode == 3) r = a - bv;
            else if (opcode == 12) r = a * bv;
            else if (opcode == 8 || opcode == 10) {
                memcpy(&dv, s->vreg[rd] + i * desize, desize);
                r = (opcode == 8) ? (dv + a * bv) : (dv - a * bv);
            }
            memcpy(dst + i * desize, &r, desize);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD three same: bitwise (AND/BIC/ORR/ORN/EOR/BSL/BIT/BIF), ADD/SUB, CMEQ/CMHI/CMHS/CMGT/CMGE, UMIN/UMAX/UMINP/UMAXP, ADDP
    if ((insn & 0x9f200400u) == 0x0e200400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 11) & 0x1fu;
        if (opcode == 3) { // Bitwise
            for (unsigned i = 0; i < nbytes; ++i) {
                uint8_t a = s->vreg[rn][i], bv = s->vreg[rm][i], d = s->vreg[rd][i];
                if (!u) {
                    if (size == 0) dst[i] = (uint8_t)(a & bv);       // AND
                    else if (size == 1) dst[i] = (uint8_t)(a & ~bv); // BIC
                    else if (size == 2) dst[i] = (uint8_t)(a | bv);  // ORR
                    else dst[i] = (uint8_t)(a | ~bv);                // ORN
                } else {
                    if (size == 0) dst[i] = (uint8_t)(a ^ bv);                   // EOR
                    else if (size == 1) dst[i] = (uint8_t)((d & a) | (~d & bv)); // BSL
                    else if (size == 2) dst[i] = (uint8_t)((bv & a) | (~bv & d)); // BIT
                    else dst[i] = (uint8_t)((~bv & a) | (bv & d));                // BIF
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        unsigned esize = 1u << size;
        unsigned lanes = nbytes / esize;
        int handled = 0;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = 0, bv = 0, r = 0;
            memcpy(&a, s->vreg[rn] + i * esize, esize);
            memcpy(&bv, s->vreg[rm] + i * esize, esize);
            if (opcode == 16) { // ADD (u=0) / SUB (u=1)
                handled = 1;
                r = u ? (a - bv) : (a + bv);
            } else if (opcode == 0 || opcode == 2 || opcode == 4) { // SHADD/UHADD(0), SRHADD/URHADD(2), SHSUB/UHSUB(4)
                handled = 1;
                if (u) {
                    if (opcode == 4) r = (a - bv) >> 1;
                    else r = (a >> 1) + (bv >> 1) + ((opcode == 2) ? ((a | bv) & 1u) : ((a & bv) & 1u));
                } else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : (int32_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : (int32_t)bv;
                    if (opcode == 4) r = (uint64_t)((sa - sb) >> 1);
                    else r = (uint64_t)((sa + sb + (opcode == 2 ? 1 : 0)) >> 1);
                }
            } else if (opcode == 22 && (esize == 2 || esize == 4)) { // SQDMULH (u=0) / SQRDMULH (u=1)
                handled = 1;
                int64_t sa = (esize == 2) ? (int16_t)a : (int32_t)a;
                int64_t sb = (esize == 2) ? (int16_t)bv : (int32_t)bv;
                int64_t prod = 2 * sa * sb + (u ? (INT64_C(1) << (esize * 8u - 1u)) : 0);
                int64_t res = prod >> (esize * 8u);
                int64_t smax = (esize == 2) ? INT16_MAX : INT32_MAX;
                if (res > smax) res = smax;
                r = (uint64_t)res;
            } else if (opcode == 1 || opcode == 5) { // SQADD/UQADD (1), SQSUB/UQSUB (5)
                handled = 1;
                uint64_t mask = (esize == 8) ? ~UINT64_C(0) : ((UINT64_C(1) << (esize * 8u)) - 1u);
                if (u) {
                    if (opcode == 1) {
                        r = (a > mask - bv) ? mask : (a + bv);
                    } else {
                        r = (a < bv) ? 0 : (a - bv);
                    }
                } else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : esize == 4 ? (int32_t)bv : (int64_t)bv;
                    int64_t smin = (esize == 8) ? INT64_MIN : -(INT64_C(1) << (esize * 8u - 1u));
                    int64_t smax = (esize == 8) ? INT64_MAX : ((INT64_C(1) << (esize * 8u - 1u)) - 1);
                    if (esize < 8) {
                        int64_t t = (opcode == 1) ? (sa + sb) : (sa - sb);
                        if (t > smax) t = smax;
                        else if (t < smin) t = smin;
                        r = (uint64_t)t;
                    } else if (opcode == 1) {
                        if (sb > 0 && sa > INT64_MAX - sb) r = (uint64_t)INT64_MAX;
                        else if (sb < 0 && sa < INT64_MIN - sb) r = (uint64_t)INT64_MIN;
                        else r = (uint64_t)(sa + sb);
                    } else {
                        if (sb < 0 && sa > INT64_MAX + sb) r = (uint64_t)INT64_MAX;
                        else if (sb > 0 && sa < INT64_MIN + sb) r = (uint64_t)INT64_MIN;
                        else r = (uint64_t)(sa - sb);
                    }
                }
            } else if (opcode == 17) { // CMTST (u=0) / CMEQ (u=1)
                handled = 1;
                r = u ? ((a == bv) ? ~UINT64_C(0) : 0) : ((a & bv) ? ~UINT64_C(0) : 0);
            } else if (opcode == 18) { // MLA (u=0) / MLS (u=1)
                handled = 1;
                uint64_t dv = 0;
                memcpy(&dv, s->vreg[rd] + i * esize, esize);
                r = u ? (dv - a * bv) : (dv + a * bv);
            } else if (opcode == 6) { // CMGT (u=0) / CMHI (u=1)
                handled = 1;
                if (u) r = (a > bv) ? ~UINT64_C(0) : 0;
                else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : esize == 4 ? (int32_t)bv : (int64_t)bv;
                    r = (sa > sb) ? ~UINT64_C(0) : 0;
                }
            } else if (opcode == 7) { // CMGE (u=0) / CMHS (u=1)
                handled = 1;
                if (u) r = (a >= bv) ? ~UINT64_C(0) : 0;
                else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : esize == 4 ? (int32_t)bv : (int64_t)bv;
                    r = (sa >= sb) ? ~UINT64_C(0) : 0;
                }
            } else if (opcode == 12 || opcode == 13) { // SMAX/UMAX (12), SMIN/UMIN (13)
                handled = 1;
                if (u) r = (opcode == 12) ? (a > bv ? a : bv) : (a < bv ? a : bv);
                else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : esize == 4 ? (int32_t)bv : (int64_t)bv;
                    r = (uint64_t)((opcode == 12) ? (sa > sb ? sa : sb) : (sa < sb ? sa : sb));
                }
            } else if (opcode == 20 || opcode == 21 || opcode == 23) {
                handled = 1;
                // Pairwise: SMAXP/UMAXP (20), SMINP/UMINP (21), ADDP (23)
                const unsigned char *src = (i < lanes / 2) ? s->vreg[rn] : s->vreg[rm];
                unsigned pi = (i < lanes / 2) ? i : (i - lanes / 2);
                uint64_t p0 = 0, p1 = 0;
                memcpy(&p0, src + (2 * pi) * esize, esize);
                memcpy(&p1, src + (2 * pi + 1) * esize, esize);
                if (opcode == 23) r = p0 + p1;
                else if (u) r = (opcode == 20) ? (p0 > p1 ? p0 : p1) : (p0 < p1 ? p0 : p1);
                else {
                    int64_t s0 = esize == 1 ? (int8_t)p0 : esize == 2 ? (int16_t)p0 : esize == 4 ? (int32_t)p0 : (int64_t)p0;
                    int64_t s1 = esize == 1 ? (int8_t)p1 : esize == 2 ? (int16_t)p1 : esize == 4 ? (int32_t)p1 : (int64_t)p1;
                    r = (uint64_t)((opcode == 20) ? (s0 > s1 ? s0 : s1) : (s0 < s1 ? s0 : s1));
                }
            } else if (opcode == 8) { // SSHL (u=0) / USHL (u=1)
                handled = 1;
                int sh = (int)(int8_t)(bv & 0xffu);
                int ebits = (int)(esize * 8u);
                if (sh >= 0) {
                    r = (sh >= ebits) ? 0 : (a << sh);
                } else {
                    int rsh = -sh;
                    if (u) {
                        r = (rsh >= ebits) ? 0 : (a >> rsh);
                    } else {
                        int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                        r = (uint64_t)(rsh >= ebits ? (sa >> 63) : (sa >> rsh));
                    }
                }
            } else if (opcode == 14 || opcode == 15) { // SABD/UABD (14), SABA/UABA (15)
                handled = 1;
                uint64_t diff;
                if (u) {
                    diff = (a > bv) ? (a - bv) : (bv - a);
                } else {
                    int64_t sa = esize == 1 ? (int8_t)a : esize == 2 ? (int16_t)a : esize == 4 ? (int32_t)a : (int64_t)a;
                    int64_t sb = esize == 1 ? (int8_t)bv : esize == 2 ? (int16_t)bv : esize == 4 ? (int32_t)bv : (int64_t)bv;
                    diff = (sa > sb) ? ((uint64_t)sa - (uint64_t)sb) : ((uint64_t)sb - (uint64_t)sa);
                }
                if (opcode == 15) {
                    uint64_t dv = 0;
                    memcpy(&dv, s->vreg[rd] + i * esize, esize);
                    r = dv + diff;
                } else {
                    r = diff;
                }
            } else if (opcode == 19) { // MUL
                handled = 1;
                r = a * bv;
            }
            memcpy(dst + i * esize, &r, esize);
        }
        // AdvSIMD three-same FP:
        //   op=24 u=0: FMAXNM(sz1=0) / FMINNM(sz1=1)
        //   op=25 u=0: FMLA(sz1=0) / FMLS(sz1=1)
        //   op=26 u=0: FADD(sz1=0) / FSUB(sz1=1)
        //   op=26 u=1: FADDP(sz1=0) / FABD(sz1=1)
        //   op=27 u=1 sz1=0: FMUL
        //   op=28: FCMEQ(u=0,sz1=0) / FCMGE(u=1,sz1=0) / FCMGT(u=1,sz1=1)
        //   op=30 u=0: FMAX(sz1=0) / FMIN(sz1=1)
        //   op=31 u=1 sz1=0: FDIV
        unsigned sz1 = (size >> 1) & 1u;
        int is_fp_3same = ((opcode == 24 || opcode == 30)) ||
                          (opcode == 25 && u == 0) ||
                          (opcode == 26) ||
                          ((opcode == 27 || opcode == 31) && u == 1 && !sz1) ||
                          (opcode == 28 && (u == 1 || !sz1));
        if (is_fp_3same) {
            handled = 1;
            unsigned dbl = size & 1u;
            unsigned fpair = (u == 1 && (opcode == 24 || opcode == 30 || (opcode == 26 && !sz1)));
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua, ub, ud = 0;
                    if (fpair) {
                        const unsigned char *src = (i < flanes / 2u) ? s->vreg[rn] : s->vreg[rm];
                        unsigned pi = (i < flanes / 2u) ? i : (i - flanes / 2u);
                        memcpy(&ua, src + (2u * pi) * 4u, 4);
                        memcpy(&ub, src + (2u * pi + 1u) * 4u, 4);
                    } else {
                        memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                        memcpy(&ub, s->vreg[rm] + i * 4u, 4);
                        memcpy(&ud, s->vreg[rd] + i * 4u, 4);
                    }
                    float fa = u32_to_f32(ua), fb = u32_to_f32(ub), fd = u32_to_f32(ud), fr = 0.0f;
                    uint32_t ur = 0;
                    if (opcode == 28) {
                        int cond = (u == 0) ? (fa == fb) : (sz1 ? (fa > fb) : (fa >= fb));
                        ur = cond ? UINT32_MAX : 0u;
                    } else {
                        if (opcode == 24) { // FMAXNM / FMINNM / FMAXNMP / FMINNMP
                            if (isnan(fa) && isnan(fb)) fr = fa;
                            else if (isnan(fa)) fr = fb;
                            else if (isnan(fb)) fr = fa;
                            else if (fa == 0.0f && fb == 0.0f) fr = !sz1 ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                            else fr = !sz1 ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                        } else if (opcode == 30) { // FMAX / FMIN / FMAXP / FMINP
                            if (isnan(fa)) fr = fa;
                            else if (isnan(fb)) fr = fb;
                            else if (fa == 0.0f && fb == 0.0f) fr = !sz1 ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                            else fr = !sz1 ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                        } else if (opcode == 25) fr = sz1 ? fmaf(-fa, fb, fd) : fmaf(fa, fb, fd);
                        else if (opcode == 26) fr = u ? (sz1 ? fabsf(fa - fb) : (fa + fb)) : (sz1 ? (fa - fb) : (fa + fb));
                        else if (opcode == 27) fr = fa * fb;
                        else fr = fa / fb;
                        ur = f32_to_u32(fr);
                    }
                    memcpy(dst + i * 4u, &ur, 4);
                }
            } else {
                unsigned flanes = nbytes / 8u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint64_t ua, ub, ud = 0;
                    if (fpair) {
                        const unsigned char *src = (i < flanes / 2u) ? s->vreg[rn] : s->vreg[rm];
                        unsigned pi = (i < flanes / 2u) ? i : (i - flanes / 2u);
                        memcpy(&ua, src + (2u * pi) * 8u, 8);
                        memcpy(&ub, src + (2u * pi + 1u) * 8u, 8);
                    } else {
                        memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                        memcpy(&ub, s->vreg[rm] + i * 8u, 8);
                        memcpy(&ud, s->vreg[rd] + i * 8u, 8);
                    }
                    double fa = u64_to_f64(ua), fb = u64_to_f64(ub), fd = u64_to_f64(ud), fr = 0.0;
                    uint64_t ur = 0;
                    if (opcode == 28) {
                        int cond = (u == 0) ? (fa == fb) : (sz1 ? (fa > fb) : (fa >= fb));
                        ur = cond ? UINT64_MAX : 0u;
                    } else {
                        if (opcode == 24) { // FMAXNM / FMINNM / FMAXNMP / FMINNMP
                            if (isnan(fa) && isnan(fb)) fr = fa;
                            else if (isnan(fa)) fr = fb;
                            else if (isnan(fb)) fr = fa;
                            else if (fa == 0.0 && fb == 0.0) fr = !sz1 ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                            else fr = !sz1 ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                        } else if (opcode == 30) { // FMAX / FMIN / FMAXP / FMINP
                            if (isnan(fa)) fr = fa;
                            else if (isnan(fb)) fr = fb;
                            else if (fa == 0.0 && fb == 0.0) fr = !sz1 ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                            else fr = !sz1 ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                        } else if (opcode == 25) fr = sz1 ? fma(-fa, fb, fd) : fma(fa, fb, fd);
                        else if (opcode == 26) fr = u ? (sz1 ? fabs(fa - fb) : (fa + fb)) : (sz1 ? (fa - fb) : (fa + fb));
                        else if (opcode == 27) fr = fa * fb;
                        else fr = fa / fb;
                        ur = f64_to_u64(fr);
                    }
                    memcpy(dst + i * 8u, &ur, 8);
                }
            }
        }
        if (!handled) return 1;
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD across lanes: UMAXV (0x2e30a800), UMINV (0x2e31a800), ADDV (0x0e31b800)
    if ((insn & 0x9f3e0c00u) == 0x0e300800u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0x1fu;
        unsigned esize = 1u << size;
        unsigned lanes = nbytes / esize;
        uint64_t acc = 0;
        if (opcode == 0x0a || opcode == 0x1a) { // SMAXV/UMAXV (0x0a), SMINV/UMINV (0x1a)
            memcpy(&acc, s->vreg[rn], esize);
            for (unsigned i = 1; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                if (u) acc = (opcode == 0x0a) ? (v > acc ? v : acc) : (v < acc ? v : acc);
                else {
                    int64_t sa = esize == 1 ? (int8_t)acc : esize == 2 ? (int16_t)acc : (int32_t)acc;
                    int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : (int32_t)v;
                    acc = (uint64_t)((opcode == 0x0a) ? (sv > sa ? sv : sa) : (sv < sa ? sv : sa));
                }
            }
        } else if (opcode == 0x1b) { // ADDV
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                acc += v;
            }
        } else if (u == 1 && (size & 1u) == 0 && (opcode == 0x0c || opcode == 0x0f)) {
            // FMAXV/FMINV (0x0f), FMAXNMV/FMINNMV (0x0c), F32 (4S)
            unsigned is_min = (size >> 1) & 1u;
            unsigned nm = (opcode == 0x0c);
            uint32_t ua;
            memcpy(&ua, s->vreg[rn], 4);
            float best = u32_to_f32(ua);
            for (unsigned i = 1; i < 4u; ++i) {
                memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                float fv = u32_to_f32(ua);
                if (nm) {
                    if (isnan(best)) best = fv;
                    else if (!isnan(fv)) {
                        if (best == 0.0f && fv == 0.0f) best = is_min ? (signbit(best) ? best : fv) : (signbit(best) ? fv : best);
                        else best = is_min ? (fv < best ? fv : best) : (fv > best ? fv : best);
                    }
                } else {
                    if (isnan(best) || isnan(fv)) best = isnan(best) ? best : fv;
                    else if (best == 0.0f && fv == 0.0f) best = is_min ? (signbit(best) ? best : fv) : (signbit(best) ? fv : best);
                    else best = is_min ? (fv < best ? fv : best) : (fv > best ? fv : best);
                }
            }
            uint32_t ur = f32_to_u32(best);
            memcpy(dst, &ur, 4);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        } else {
            return 1;
        }
        memcpy(dst, &acc, esize);
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD two-reg misc: CMEQ #0 (0x0e209800), NOT/MVN (0x2e205800), RBIT (0x2e605800), REV64/REV32/REV16, CNT
    if ((insn & 0x9f3e0c00u) == 0x0e200800u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0x1fu;
        unsigned esize = 1u << size;
        unsigned lanes = nbytes / esize;
        if (u == 1 && opcode == 4 && size <= 2) { // CLZ (8B/16B/4H/8H/2S/4S)
            unsigned ebits = esize * 8u;
            for (unsigned i = 0; i < lanes; ++i) {
                uint32_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                uint32_t cnt = v ? ((uint32_t)__builtin_clz(v) - (32u - ebits)) : ebits;
                memcpy(dst + i * esize, &cnt, esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((opcode == 2 || opcode == 6) && size <= 2) { // SADDLP/UADDLP (2), SADALP/UADALP (6)
            unsigned desize = esize * 2u;
            unsigned dlanes = nbytes / desize;
            for (unsigned i = 0; i < dlanes; ++i) {
                uint64_t a = 0, bv = 0, dv = 0;
                memcpy(&a, s->vreg[rn] + (2u * i) * esize, esize);
                memcpy(&bv, s->vreg[rn] + (2u * i + 1u) * esize, esize);
                if (!u) {
                    a = (uint64_t)(esize == 1 ? (int64_t)(int8_t)a : esize == 2 ? (int64_t)(int16_t)a : (int64_t)(int32_t)a);
                    bv = (uint64_t)(esize == 1 ? (int64_t)(int8_t)bv : esize == 2 ? (int64_t)(int16_t)bv : (int64_t)(int32_t)bv);
                }
                uint64_t r = a + bv;
                if (opcode == 6) {
                    memcpy(&dv, s->vreg[rd] + i * desize, desize);
                    r += dv;
                }
                memcpy(dst + i * desize, &r, desize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 1 && opcode == 5 && size == 0) { // NOT
            for (unsigned i = 0; i < nbytes; ++i) dst[i] = (uint8_t)~s->vreg[rn][i];
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 0 && opcode == 5 && size == 0) { // CNT
            for (unsigned i = 0; i < nbytes; ++i) dst[i] = (uint8_t)__builtin_popcount(s->vreg[rn][i]);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (opcode == 8 || opcode == 9 || opcode == 10) {
            // CMGT #0 (op=8,u=0), CMGE #0 (op=8,u=1), CMEQ #0 (op=9,u=0), CMLE #0 (op=9,u=1), CMLT #0 (op=10,u=0)
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : esize == 4 ? (int32_t)v : (int64_t)v;
                int cond = 0;
                if (opcode == 8) cond = u ? (sv >= 0) : (sv > 0);
                else if (opcode == 9) cond = u ? (sv <= 0) : (sv == 0);
                else cond = (sv < 0);
                uint64_t r = cond ? ~UINT64_C(0) : 0;
                memcpy(dst + i * esize, &r, esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (opcode == 11) { // ABS (u=0) / NEG (u=1)
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                uint64_t r;
                if (u) {
                    r = -v;
                } else {
                    int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : esize == 4 ? (int32_t)v : (int64_t)v;
                    r = (sv < 0) ? (uint64_t)(-(uint64_t)sv) : (uint64_t)sv;
                }
                memcpy(dst + i * esize, &r, esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (opcode == 18 && u == 0 && size <= 2) { // XTN / XTN2
            unsigned src_esize = esize * 2u;
            unsigned nlanes = 8u / esize;
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < nlanes; ++i)
                memcpy(dst + base + i * esize, s->vreg[rn] + i * src_esize, esize);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (((opcode == 20) || (opcode == 18 && u == 1)) && size <= 2) { // SQXTN(u=0,20), UQXTN(u=1,20), SQXTUN(u=1,18)
            unsigned src_esize = esize * 2u;
            unsigned nlanes = 8u / esize;
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < nlanes; ++i) {
                uint64_t v = 0, r = 0;
                memcpy(&v, s->vreg[rn] + i * src_esize, src_esize);
                if (opcode == 18) { // SQXTUN: signed -> unsigned saturating
                    int64_t sv = src_esize == 2 ? (int16_t)v : src_esize == 4 ? (int32_t)v : (int64_t)v;
                    uint64_t umax = (UINT64_C(1) << (esize * 8u)) - 1u;
                    r = (sv < 0) ? 0u : ((uint64_t)sv > umax ? umax : (uint64_t)sv);
                } else if (u) { // UQXTN: unsigned -> unsigned saturating
                    uint64_t umax = (UINT64_C(1) << (esize * 8u)) - 1u;
                    r = (v > umax) ? umax : v;
                } else { // SQXTN: signed -> signed saturating
                    int64_t sv = src_esize == 2 ? (int16_t)v : src_esize == 4 ? (int32_t)v : (int64_t)v;
                    int64_t smin = -(INT64_C(1) << (esize * 8u - 1u));
                    int64_t smax = (INT64_C(1) << (esize * 8u - 1u)) - 1;
                    if (sv < smin) sv = smin;
                    else if (sv > smax) sv = smax;
                    r = (uint64_t)sv;
                }
                memcpy(dst + base + i * esize, &r, esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 1 && opcode == 5 && size == 1) { // RBIT
            for (unsigned i = 0; i < nbytes; ++i) {
                uint8_t v = s->vreg[rn][i], r = 0;
                for (int k = 0; k < 8; ++k) r = (uint8_t)((r << 1) | ((v >> k) & 1u));
                dst[i] = r;
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((size & 2u) && (opcode == 15 || (opcode == 31 && u == 1))) { // FABS (u=0,op=15), FNEG (u=1,op=15), FSQRT (u=1,op=31)
            unsigned dbl = size & 1u;
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                    float fa = u32_to_f32(ua);
                    float fr = (opcode == 31) ? sqrtf(fa) : (u ? -fa : fabsf(fa));
                    uint32_t ur = f32_to_u32(fr);
                    memcpy(dst + i * 4u, &ur, 4);
                }
            } else {
                unsigned flanes = nbytes / 8u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint64_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                    double fa = u64_to_f64(ua);
                    double fr = (opcode == 31) ? sqrt(fa) : (u ? -fa : fabs(fa));
                    uint64_t ur = f64_to_u64(fr);
                    memcpy(dst + i * 8u, &ur, 8);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((size & 2u) && opcode == 27) { // FCVTZS (u=0) / FCVTZU (u=1) vector
            unsigned dbl = size & 1u;
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua, ur = 0;
                    memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                    double x = trunc((double)u32_to_f32(ua));
                    if (!isnan(x)) {
                        if (!u) {
                            if (x >= 2147483648.0) ur = (uint32_t)INT32_MAX;
                            else if (x < -2147483648.0) ur = (uint32_t)INT32_MIN;
                            else ur = (uint32_t)(int32_t)x;
                        } else {
                            if (x <= 0.0) ur = 0;
                            else if (x >= 4294967296.0) ur = UINT32_MAX;
                            else ur = (uint32_t)x;
                        }
                    }
                    memcpy(dst + i * 4u, &ur, 4);
                }
            } else {
                unsigned flanes = nbytes / 8u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint64_t ua, ur = 0;
                    memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                    double x = trunc(u64_to_f64(ua));
                    if (!isnan(x)) {
                        if (!u) {
                            if (x >= 9223372036854775808.0) ur = (uint64_t)INT64_MAX;
                            else if (x < -9223372036854775808.0) ur = (uint64_t)INT64_MIN;
                            else ur = (uint64_t)(int64_t)x;
                        } else {
                            if (x <= 0.0) ur = 0;
                            else if (x >= 18446744073709551616.0) ur = UINT64_MAX;
                            else ur = (uint64_t)x;
                        }
                    }
                    memcpy(dst + i * 8u, &ur, 8);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 0 && size == 1 && opcode == 22) { // FCVTN (q=0) / FCVTN2 (q=1): 2x f64 -> 2x f32
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < 2u; ++i) {
                uint64_t ua;
                memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                uint32_t ur = f32_to_u32((float)u64_to_f64(ua));
                memcpy(dst + base + i * 4u, &ur, 4);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 0 && size == 1 && opcode == 23) { // FCVTL (q=0) / FCVTL2 (q=1): 2x f32 -> 2x f64
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < 2u; ++i) {
                uint32_t ua;
                memcpy(&ua, s->vreg[rn] + base + i * 4u, 4);
                uint64_t ur = f64_to_u64((double)u32_to_f32(ua));
                memcpy(dst + i * 8u, &ur, 8);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (opcode == 24 || opcode == 25) { // FRINT{N,M,P,Z,A,X,I} vector
            unsigned sz1 = (size >> 1) & 1u;
            unsigned dbl = size & 1u;
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                    float x = u32_to_f32(ua), r;
                    if (!u && !sz1 && opcode == 24) r = rintf(x);
                    else if (!u && sz1 && opcode == 24) r = floorf(x);
                    else if (!u && !sz1 && opcode == 25) r = ceilf(x);
                    else if (!u && sz1 && opcode == 25) r = truncf(x);
                    else if (u && !sz1 && opcode == 24) r = roundf(x);
                    else r = nearbyintf(x);
                    uint32_t ur = f32_to_u32(r);
                    memcpy(dst + i * 4u, &ur, 4);
                }
            } else {
                unsigned flanes = nbytes / 8u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint64_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                    double x = u64_to_f64(ua), r;
                    if (!u && !sz1 && opcode == 24) r = rint(x);
                    else if (!u && sz1 && opcode == 24) r = floor(x);
                    else if (!u && !sz1 && opcode == 25) r = ceil(x);
                    else if (!u && sz1 && opcode == 25) r = trunc(x);
                    else if (u && !sz1 && opcode == 24) r = round(x);
                    else r = nearbyint(x);
                    uint64_t ur = f64_to_u64(r);
                    memcpy(dst + i * 8u, &ur, 8);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (opcode == 0 || opcode == 1) { // REV64 (u=0,op=0), REV32 (u=1,op=0), REV16 (u=0,op=1)
            unsigned csize = (opcode == 1) ? 2u : (u ? 4u : 8u);
            for (unsigned off = 0; off < nbytes; off += csize) {
                for (unsigned j = 0; j < csize; j += esize)
                    memcpy(dst + off + j, s->vreg[rn] + off + (csize - esize - j), esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
    }

    // AdvSIMD shift by immediate: SHL / USHR / SSHR / SHRN
    if ((insn & 0x9f800400u) == 0x0f000400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned immh = (insn >> 19) & 0xfu;
        unsigned immb = (insn >> 16) & 7u;
        unsigned opcode = (insn >> 11) & 0x1fu;
        if (immh) {
            unsigned esize = (immh & 8u) ? 8u : (immh & 4u) ? 4u : (immh & 2u) ? 2u : 1u;
            unsigned ebits = esize * 8u;
            unsigned imm = (immh << 3) | immb;
            if (opcode == 20 && immh < 8) { // SSHLL/SSHLL2 (u=0) / USHLL/USHLL2 (u=1)
                unsigned dst_esize = esize * 2u;
                unsigned shift = imm - ebits;
                unsigned nlanes = 8u / esize;
                unsigned src_base = q ? 8u : 0u;
                for (unsigned i = 0; i < nlanes; ++i) {
                    uint64_t v = 0;
                    memcpy(&v, s->vreg[rn] + src_base + i * esize, esize);
                    if (!u) {
                        int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : (int32_t)v;
                        v = (uint64_t)sv;
                    }
                    uint64_t r = v << shift;
                    memcpy(dst + i * dst_esize, &r, dst_esize);
                }
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            if (opcode == 16 && immh < 8) { // SHRN (u=0) / RSHRN (u=1) narrowing right shift
                unsigned src_esize = esize * 2u;
                unsigned shift = src_esize * 8u - imm;
                unsigned lanes = 8u / esize;
                if (q) memcpy(dst, s->vreg[rd], 8);
                unsigned base = q ? 8u : 0u;
                for (unsigned i = 0; i < lanes; ++i) {
                    uint64_t v = 0;
                    memcpy(&v, s->vreg[rn] + i * src_esize, src_esize);
                    uint64_t r = (u && shift > 0) ? ((v >> shift) + ((v >> (shift - 1u)) & 1u)) : (v >> shift);
                    memcpy(dst + base + i * esize, &r, esize);
                }
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            unsigned lanes = nbytes / esize;
            int sh_handled = 0;
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0, dv = 0, r = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                memcpy(&dv, s->vreg[rd] + i * esize, esize);
                if (opcode == 10 && !u) { // SHL
                    sh_handled = 1;
                    unsigned shift = imm - ebits;
                    r = v << shift;
                } else if (opcode == 10 && u) { // SLI
                    sh_handled = 1;
                    unsigned shift = imm - ebits;
                    uint64_t lo_mask = shift ? ((UINT64_C(1) << shift) - 1u) : 0u;
                    r = (v << shift) | (dv & lo_mask);
                } else if (opcode == 8 && u) { // SRI
                    sh_handled = 1;
                    unsigned shift = 2u * ebits - imm;
                    uint64_t lo_mask = (ebits - shift >= 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << (ebits - shift)) - 1u);
                    r = (dv & ~lo_mask) | ((shift >= 64u) ? 0u : (v >> shift));
                } else if (opcode == 0 || opcode == 2 || opcode == 4 || opcode == 6) {
                    sh_handled = 1;
                    // SSHR/USHR (0), SSRA/USRA (2), SRSHR/URSHR (4), SRSRA/URSRA (6)
                    unsigned shift = 2u * ebits - imm;
                    int round = (opcode == 4 || opcode == 6);
                    int accum = (opcode == 2 || opcode == 6);
                    uint64_t shv;
                    if (u) {
                        shv = (shift >= 64u) ? 0u : (v >> shift);
                        if (round && shift > 0 && shift <= 64u) shv += (v >> (shift - 1u)) & 1u;
                    } else {
                        int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : esize == 4 ? (int32_t)v : (int64_t)v;
                        shv = (uint64_t)(shift >= 64u ? (sv >> 63) : (sv >> shift));
                        if (round && shift > 0 && shift <= 64u) shv += ((uint64_t)sv >> (shift - 1u)) & 1u;
                    }
                    r = accum ? (dv + shv) : shv;
                }
                memcpy(dst + i * esize, &r, esize);
            }
            if (!sh_handled) return 1;
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
    }

    // AdvSIMD TBL / TBX: 0x0e000000 (bit 12 is is_tbx, bits [14:13] are len)
    if ((insn & 0xbf208c00u) == 0x0e000000u) {
        unsigned tlen = ((insn >> 13) & 3u) + 1u;
        unsigned is_tbx = (insn >> 12) & 1u;
        unsigned char table[64];
        for (unsigned r = 0; r < tlen; ++r)
            memcpy(table + r * 16u, s->vreg[(rn + r) & 31u], 16);
        unsigned limit = tlen * 16u;
        for (unsigned i = 0; i < nbytes; ++i) {
            unsigned idx = s->vreg[rm][i];
            if (idx < limit) dst[i] = table[idx];
            else dst[i] = is_tbx ? s->vreg[rd][i] : 0u;
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD EXT: 0x2e000000
    if ((insn & 0xbf208400u) == 0x2e000000u) {
        unsigned imm4 = (insn >> 11) & 0xfu;
        unsigned char cat[32];
        memcpy(cat, s->vreg[rn], nbytes);
        memcpy(cat + nbytes, s->vreg[rm], nbytes);
        memcpy(dst, cat + imm4, nbytes);
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD permute: UZP1/TRN1/ZIP1/UZP2/TRN2/ZIP2
    if ((insn & 0xbf208c00u) == 0x0e000800u) {
        unsigned opcode = (insn >> 12) & 7u;
        unsigned esize = 1u << size;
        unsigned lanes = nbytes / esize;
        unsigned char cat[32];
        memcpy(cat, s->vreg[rn], nbytes);
        memcpy(cat + nbytes, s->vreg[rm], nbytes);
        if (opcode == 1 || opcode == 5) { // UZP1 (1) / UZP2 (5)
            unsigned odd = (opcode == 5) ? 1u : 0u;
            for (unsigned i = 0; i < lanes; ++i)
                memcpy(dst + i * esize, cat + (2u * i + odd) * esize, esize);
        } else if (opcode == 3 || opcode == 7) { // ZIP1 (3) / ZIP2 (7)
            unsigned half = (opcode == 7) ? (lanes / 2u) : 0u;
            for (unsigned i = 0; i < lanes / 2u; ++i) {
                memcpy(dst + (2u * i) * esize, s->vreg[rn] + (half + i) * esize, esize);
                memcpy(dst + (2u * i + 1u) * esize, s->vreg[rm] + (half + i) * esize, esize);
            }
        } else if (opcode == 2 || opcode == 6) { // TRN1 (2) / TRN2 (6)
            unsigned odd = (opcode == 6) ? 1u : 0u;
            for (unsigned i = 0; i < lanes; i += 2u) {
                memcpy(dst + i * esize, s->vreg[rn] + (i + odd) * esize, esize);
                memcpy(dst + (i + 1u) * esize, s->vreg[rm] + (i + odd) * esize, esize);
            }
        } else {
            return 1;
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD scalar DUP (element): MOV Bd/Hd/Sd/Dd, Vn.<Ts>[idx] (0x5e000400)
    if ((insn & 0xffe0fc00u) == 0x5e000400u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            if (tz <= 3u) {
                unsigned esize = 1u << tz;
                unsigned idx = imm5 >> (tz + 1u);
                if ((idx + 1u) * esize <= 16u) {
                    memcpy(dst, s->vreg[rn] + idx * esize, esize);
                    memcpy(s->vreg[rd], dst, 16);
                    return 0;
                }
            }
        }
    }

    // AdvSIMD scalar/vector SCVTF (U=0) / UCVTF (U=1): int32->f32 (sz=0), int64->f64 (sz=1)
    if ((insn & 0xdfbffc00u) == 0x5e21d800u || (insn & 0x9fbffc00u) == 0x0e21d800u) {
        unsigned is_scalar = (insn >> 28) & 1u;
        unsigned u = (insn >> 29) & 1u;
        unsigned sz = (insn >> 22) & 1u;
        unsigned lanes = is_scalar ? 1u : (sz ? 2u : (q ? 4u : 2u));
        if (sz) {
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t iv;
                memcpy(&iv, s->vreg[rn] + i * 8u, 8);
                double dv = u ? (double)iv : (double)(int64_t)iv;
                memcpy(dst + i * 8u, &dv, 8);
            }
        } else {
            for (unsigned i = 0; i < lanes; ++i) {
                uint32_t iv;
                memcpy(&iv, s->vreg[rn] + i * 4u, 4);
                float fv = u ? (float)iv : (float)(int32_t)iv;
                memcpy(dst + i * 4u, &fv, 4);
            }
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD vector/scalar x indexed element:
    //   FP:  FMLA (u=0,op=1), FMLS (u=0,op=5), FMUL (u=0,op=9)
    //   INT: MLA (u=1,op=0), MLS (u=1,op=4), MUL (u=0,op=8), SQDMULH (u=0,op=12), SQRDMULH (u=0,op=13)
    if ((insn & 0x9f000400u) == 0x0f000000u || (insn & 0xdf000400u) == 0x5f000000u) {
        unsigned is_scalar = (insn >> 28) & 1u;
        unsigned u = (insn >> 29) & 1u;
        unsigned sz = (insn >> 22) & 1u;
        unsigned l = (insn >> 21) & 1u;
        unsigned m_bit = (insn >> 20) & 1u;
        unsigned em = (m_bit << 4) | ((insn >> 16) & 0xfu);
        unsigned opcode = (insn >> 12) & 0xfu;
        unsigned h = (insn >> 11) & 1u;
        if (u == 0 && ((insn >> 23) & 1u) == 1u && (opcode == 1 || opcode == 5 || opcode == 9)) {
            unsigned idx = sz ? h : ((h << 1) | l);
            unsigned lanes = is_scalar ? 1u : (sz ? 2u : (q ? 4u : 2u));
            if (sz) {
                double e;
                memcpy(&e, s->vreg[em] + idx * 8u, 8);
                for (unsigned i = 0; i < lanes; ++i) {
                    double a, acc, r;
                    memcpy(&a, s->vreg[rn] + i * 8u, 8);
                    memcpy(&acc, s->vreg[rd] + i * 8u, 8);
                    if (opcode == 1) r = fma(a, e, acc);
                    else if (opcode == 5) r = fma(-a, e, acc);
                    else r = a * e;
                    memcpy(dst + i * 8u, &r, 8);
                }
            } else {
                float e;
                memcpy(&e, s->vreg[em] + idx * 4u, 4);
                for (unsigned i = 0; i < lanes; ++i) {
                    float a, acc, r;
                    memcpy(&a, s->vreg[rn] + i * 4u, 4);
                    memcpy(&acc, s->vreg[rd] + i * 4u, 4);
                    if (opcode == 1) r = fmaf(a, e, acc);
                    else if (opcode == 5) r = fmaf(-a, e, acc);
                    else r = a * e;
                    memcpy(dst + i * 4u, &r, 4);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((size == 1 || size == 2) &&
            ((u == 1 && (opcode == 0 || opcode == 4)) ||
             (u == 0 && (opcode == 8 || opcode == 12 || opcode == 13)))) {
            unsigned esize = 1u << size; // 2 or 4
            unsigned idx = (size == 1) ? ((h << 2) | (l << 1) | m_bit) : ((h << 1) | l);
            unsigned ireg = (size == 1) ? ((insn >> 16) & 0xfu) : em;
            unsigned lanes = is_scalar ? 1u : (nbytes / esize);
            uint64_t ev = 0;
            memcpy(&ev, s->vreg[ireg] + idx * esize, esize);
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t a = 0, dv = 0, r = 0;
                memcpy(&a, s->vreg[rn] + i * esize, esize);
                memcpy(&dv, s->vreg[rd] + i * esize, esize);
                if (opcode == 8) r = a * ev;
                else if (opcode == 0) r = dv + a * ev;
                else if (opcode == 4) r = dv - a * ev;
                else {
                    int64_t sa = (esize == 2) ? (int16_t)a : (int32_t)a;
                    int64_t sb = (esize == 2) ? (int16_t)ev : (int32_t)ev;
                    int64_t prod = 2 * sa * sb + (opcode == 13 ? (INT64_C(1) << (esize * 8u - 1u)) : 0);
                    int64_t res = prod >> (esize * 8u);
                    int64_t smax = (esize == 2) ? INT16_MAX : INT32_MAX;
                    if (res > smax) res = smax;
                    r = (uint64_t)res;
                }
                memcpy(dst + i * esize, &r, esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
    }

    // AdvSIMD scalar pairwise: FADDP Sd, Vn.2S (0x7e30d800) / FADDP Dd, Vn.2D (0x7e70d800)
    if ((insn & 0xffbffc00u) == 0x7e30d800u) {
        unsigned sz = (insn >> 22) & 1u;
        if (sz) {
            uint64_t u0, u1;
            memcpy(&u0, s->vreg[rn], 8);
            memcpy(&u1, s->vreg[rn] + 8, 8);
            uint64_t ur = f64_to_u64(u64_to_f64(u0) + u64_to_f64(u1));
            memcpy(dst, &ur, 8);
        } else {
            uint32_t u0, u1;
            memcpy(&u0, s->vreg[rn], 4);
            memcpy(&u1, s->vreg[rn] + 4, 4);
            uint32_t ur = f32_to_u32(u32_to_f32(u0) + u32_to_f32(u1));
            memcpy(dst, &ur, 4);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // AdvSIMD scalar pairwise: ADDP Dd, Vn.2D (0x5ef1b800)
    if ((insn & 0xfffffc00u) == 0x5ef1b800u) {
        uint64_t u0, u1;
        memcpy(&u0, s->vreg[rn], 8);
        memcpy(&u1, s->vreg[rn] + 8, 8);
        uint64_t ur = u0 + u1;
        memcpy(dst, &ur, 8);
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    return 1;
}

// CRC32 and CRC32C (Arm ARM, "CRC32", "CRC32C"): the bit-reflected CRC of the low 8 << sz bits of
// `data` onto `crc`, with the polynomial 0x04C11DB7 (CRC32) or 0x1EDC6F41 (CRC32C, C set), without
// the initial or final inversion. Reads no state, so a block may call it anywhere.
static uint64_t helper_crc32(void *state, uint64_t crc, uint64_t data, uint64_t kind) {
    (void)state;
    const uint32_t reflected = kind & 4 ? 0x82F63B78u : 0xEDB88320u;
    unsigned bits = 8u << (kind & 3);
    uint32_t value = (uint32_t)crc;
    for (unsigned i = 0; i < bits; ++i) {
        value ^= (uint32_t)(data >> i) & 1u;
        value = (value >> 1) ^ (reflected & (0u - (value & 1u)));
    }
    return value;
}

static const IrHelper helper_mrs_def = {"aarch64_mrs", helper_mrs, IR_HELPER_READS_STATE, AARCH64_HELPER_MRS, 1};
static const IrHelper helper_fp_def = {"aarch64_fp_op", helper_fp_op, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                       AARCH64_HELPER_FP_OP, 1};
static const IrHelper helper_simd_def = {"aarch64_simd_op", helper_simd_op,
                                         IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, AARCH64_HELPER_SIMD_OP, 1};

static const IrHelper helper_crc32_def = {"aarch64_crc32", helper_crc32, 0, AARCH64_HELPER_CRC32, 1};

const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT] = {
    [AARCH64_HELPER_MRS] = &helper_mrs_def,
    [AARCH64_HELPER_FP_OP] = &helper_fp_def,
    [AARCH64_HELPER_SIMD_OP] = &helper_simd_def,
    [AARCH64_HELPER_CRC32] = &helper_crc32_def,
};

const IrGuest aarch64_ir_guest = {
    .name = "aarch64",
    .state_size = sizeof(AArch64CpuState),
    .pc_offset = AARCH64_SLOT_PC,
    .slot_name = slot_name,
    .scratch_offset = AARCH64_SLOT_SCRATCH,
    .scratch_size = sizeof(((AArch64CpuState *)0)->scratch),
    .flags_offset = AARCH64_SLOT_N,
    .flags_size = 4u * sizeof(uint32_t),
    .helpers = aarch64_ir_helpers,
    .helper_count = AARCH64_HELPER_COUNT,
    .pinned_offsets = {AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(30), AARCH64_SLOT_SP},
    .pinned_count = 4,
    .vpinned_offsets = {AARCH64_SLOT_VREG(0), AARCH64_SLOT_VREG(1), AARCH64_SLOT_VREG(2), AARCH64_SLOT_VREG(3),
                        AARCH64_SLOT_VREG(4), AARCH64_SLOT_VREG(5), AARCH64_SLOT_VREG(6), AARCH64_SLOT_VREG(7)},
    .vpinned_count = 8,
    .stack_offsets = {AARCH64_SLOT_SP, AARCH64_SLOT_X(29)},
    .stack_offset_count = 2,
};
_Static_assert(AARCH64_SLOT_V + sizeof(uint32_t) == AARCH64_SLOT_N + 4u * sizeof(uint32_t),
               "NZCV flag slots are one contiguous span");

void aarch64_cpu_state_init(AArch64CpuState *s, const AArch64CpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->env = env;
}

void aarch64_cpu_state_set_env(AArch64CpuState *s, const AArch64CpuEnv *env) { s->env = env; }

uint64_t aarch64_cpu_state_pstate(const AArch64CpuState *s) {
    return (s->n ? AARCH64_FLAG_N : 0) | (s->z ? AARCH64_FLAG_Z : 0) |
           (s->c ? AARCH64_FLAG_C : 0) | (s->v ? AARCH64_FLAG_V : 0);
}

void aarch64_cpu_state_set_pstate(AArch64CpuState *s, uint64_t pstate) {
    s->n = (pstate & AARCH64_FLAG_N) != 0;
    s->z = (pstate & AARCH64_FLAG_Z) != 0;
    s->c = (pstate & AARCH64_FLAG_C) != 0;
    s->v = (pstate & AARCH64_FLAG_V) != 0;
}

void aarch64_cpu_state_save(const AArch64CpuState *s, GuestContext *ctx) {
    memcpy(ctx->x, s->x, sizeof s->x);
    ctx->sp = s->sp;
    ctx->pc = s->pc;
    ctx->pstate = aarch64_cpu_state_pstate(s);
    ctx->fpcr = s->fpcr;
    ctx->fpsr = s->fpsr;
    if (ctx->v) memcpy(ctx->v, s->vreg, GUEST_AARCH64_VECTOR_BYTES);
}

void aarch64_cpu_state_load(AArch64CpuState *s, const GuestContext *ctx) {
    memcpy(s->x, ctx->x, sizeof s->x);
    s->sp = ctx->sp;
    s->pc = ctx->pc;
    aarch64_cpu_state_set_pstate(s, ctx->pstate);
    s->fpcr = ctx->fpcr;
    s->fpsr = ctx->fpsr;
    if (ctx->v) memcpy(s->vreg, ctx->v, GUEST_AARCH64_VECTOR_BYTES);
    // ARMv8 architectural CLREX on exception entry/return (syscall, fault, signal delivery, sigreturn).
    s->excl_addr = 0;
    s->excl_val[0] = 0;
    s->excl_val[1] = 0;
    s->excl_size = 0;
}

enum {
    SIGILL_ = 4,
    SIGTRAP_ = 5,
    SIGBUS_ = 7,
    SIGSEGV_ = 11,
    ILL_ILLOPC_ = 1,
    TRAP_BRKPT_ = 1,
    SEGV_MAPERR_ = 1,
    SEGV_ACCERR_ = 2,
    BUS_ADRERR_ = 2,
};

static void trap(AArch64CpuState *s, uint64_t sig, uint64_t code, uint64_t addr) {
    s->exit_kind = AARCH64_EXIT_TRAP;
    s->exit_info[0] = sig;
    s->exit_info[1] = code;
    s->exit_info[2] = addr;
    s->exit_info[3] = 0;
}

int aarch64_cpu_exit(AArch64CpuState *s, const IrExit *e) {
    IrExit exit = *e;
    memset(s->exit_info, 0, sizeof s->exit_info);
    switch ((IrExitKind)exit.kind) {
    case IR_EXIT_JUMP: s->exit_kind = AARCH64_EXIT_MISS; break;
    case IR_EXIT_SYSCALL: s->exit_kind = AARCH64_EXIT_SYSCALL; break;
    case IR_EXIT_FAULT:
        if (exit.fault == IR_FAULT_BUS) trap(s, SIGBUS_, BUS_ADRERR_, exit.info);
        else trap(s, SIGSEGV_, exit.fault == IR_FAULT_ACCERR ? SEGV_ACCERR_ : SEGV_MAPERR_, exit.info);
        break;
    case IR_EXIT_TRAP:
        switch ((IrTrapKind)exit.trap) {
        case IR_TRAP_BREAKPOINT: trap(s, SIGTRAP_, TRAP_BRKPT_, s->pc); break;
        case IR_TRAP_FETCH: trap(s, SIGSEGV_, SEGV_MAPERR_, exit.info); break;
        case IR_TRAP_ILLEGAL:
        case IR_TRAP_UNIMPLEMENTED:
        default:
            trap(s, SIGILL_, ILL_ILLOPC_, s->pc);
            s->exit_info[3] = exit.info;
            break;
        }
        break;
    default: trap(s, SIGILL_, ILL_ILLOPC_, s->pc); break;
    }
    return (int)s->exit_kind;
}

int aarch64_cpu_run_block(AArch64CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem) {
    IrExit exit;
    if (ir_interp_run(in, b, s, mem, &exit)) return -1;
    return aarch64_cpu_exit(s, &exit);
}
