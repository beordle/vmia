// The AArch64 guest's state and IR helpers (cpu_state.h).

#include "cpu_state.h"
#include "amx.h"

#include <math.h>
#include <stdlib.h>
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
    case AARCH64_SLOT_GUEST_APRR: return "guest_aprr";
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
    case 0xe7d6: // Apple S3_4_C15_C10_6 monotonic timebase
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

static float f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h >> 15)) << 31;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t u;
    if (exp == 0u) {
        if (mant == 0u) {
            u = sign;
        } else {
            int e = -14;
            while ((mant & 0x400u) == 0u) {
                mant <<= 1;
                --e;
            }
            mant &= 0x3ffu;
            u = sign | ((uint32_t)(e + 127) << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        u = sign | (0xffu << 23) | (mant << 13) | (mant ? 0x00400000u : 0u);
    } else {
        u = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    return u32_to_f32(u);
}

static uint16_t f32_to_f16(float f) {
    uint32_t u = f32_to_u32(f);
    uint16_t sign = (uint16_t)((u >> 16) & 0x8000u);
    uint32_t exp = (u >> 23) & 0xffu;
    uint32_t mant = u & 0x7fffffu;
    if (exp == 0xffu) {
        if (mant == 0u) return (uint16_t)(sign | 0x7c00u);
        return (uint16_t)(sign | 0x7e00u | (uint16_t)(mant >> 13));
    }
    int e = (int)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    if (e <= 0) {
        if (e < -10) return sign;
        mant |= 0x800000u;
        unsigned shift = (unsigned)(14 - e);
        uint32_t half = (mant + ((UINT32_C(1) << (shift - 1u)) - 1u) + ((mant >> shift) & 1u)) >> shift;
        return (uint16_t)(sign | (uint16_t)half);
    }
    uint32_t round_bit = (mant + 0xfffu + ((mant >> 13) & 1u));
    if (round_bit & 0x800000u) {
        round_bit = 0;
        ++e;
        if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    }
    return (uint16_t)(sign | ((uint16_t)e << 10) | (uint16_t)(round_bit >> 13));
}

static int a64_cond_eval(const AArch64CpuState *s, unsigned cond) {
    int r = 0;
    switch (cond >> 1) {
    case 0: r = s->z != 0; break;
    case 1: r = s->c != 0; break;
    case 2: r = s->n != 0; break;
    case 3: r = s->v != 0; break;
    case 4: r = s->c != 0 && s->z == 0; break;
    case 5: r = (s->n != 0) == (s->v != 0); break;
    case 6: r = s->z == 0 && (s->n != 0) == (s->v != 0); break;
    case 7: r = 1; break;
    }
    return (cond & 1u) ? !r : r;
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

    // Floating-point <-> fixed-point integer: SCVTF/UCVTF/FCVTZS/FCVTZU #fbits (0x1e000000, bit21=0)
    if ((insn & 0x5f200000u) == 0x1e000000u && ftype <= 1) {
        unsigned sf = (insn >> 31) & 1u;
        unsigned rmode = (insn >> 19) & 3u;
        unsigned op = (insn >> 16) & 7u;
        unsigned scale = (insn >> 10) & 0x3fu;
        int fbits = 64 - (int)scale;
        if (rmode == 0 && (op == 2 || op == 3)) { // SCVTF / UCVTF
            uint64_t raw = rn == 31 ? 0 : s->x[rn];
            double v;
            if (op == 2) v = sf ? (double)(int64_t)raw : (double)(int32_t)(uint32_t)raw;
            else v = sf ? (double)raw : (double)(uint32_t)raw;
            v = ldexp(v, -fbits);
            memset(s->vreg[rd], 0, 16);
            if (ftype == 0) {
                uint32_t ur = f32_to_u32((float)v);
                memcpy(s->vreg[rd], &ur, 4);
            } else {
                uint64_t ur = f64_to_u64(v);
                memcpy(s->vreg[rd], &ur, 8);
            }
            return 0;
        }
        if (rmode == 3 && (op == 0 || op == 1)) { // FCVTZS / FCVTZU
            double dv;
            if (ftype == 0) {
                uint32_t uv;
                memcpy(&uv, s->vreg[rn], 4);
                dv = (double)u32_to_f32(uv);
            } else {
                uint64_t uv;
                memcpy(&uv, s->vreg[rn], 8);
                dv = u64_to_f64(uv);
            }
            double sv = isnan(dv) ? 0.0 : trunc(ldexp(dv, fbits));
            uint64_t res = 0;
            if (isnan(dv)) res = 0;
            else if (op == 1) {
                if (sv <= 0.0) res = 0;
                else if (sf) res = sv >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)sv;
                else res = sv >= 4294967295.0 ? UINT32_MAX : (uint32_t)sv;
            } else {
                if (sf) res = sv <= -9223372036854775808.0 ? (uint64_t)INT64_MIN : (sv >= 9223372036854775808.0 ? (uint64_t)INT64_MAX : (uint64_t)(int64_t)sv);
                else res = sv <= -2147483648.0 ? (uint32_t)INT32_MIN : (sv >= 2147483647.0 ? (uint32_t)INT32_MAX : (uint32_t)(int32_t)sv);
            }
            if (rd != 31) s->x[rd] = sf ? res : (uint32_t)res;
            return 0;
        }
    }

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

    // Floating-point data-processing (1 source): FCVT Hd, Sn/Dn (op=7) and FRINT* (N, P, M, Z, A, X, I)
    if ((insn & 0x5f207c00u) == 0x1e204000u && ftype <= 1) {
        unsigned opcode = (insn >> 15) & 0x3fu;
        if (opcode == 7) { // FCVT Hd, Sn (ftype=0) / FCVT Hd, Dn (ftype=1)
            float x;
            if (ftype == 0) {
                uint32_t un;
                memcpy(&un, s->vreg[rn], 4);
                x = u32_to_f32(un);
            } else {
                uint64_t un;
                memcpy(&un, s->vreg[rn], 8);
                x = (float)u64_to_f64(un);
            }
            uint16_t hr = f32_to_f16(x);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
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

    // Scalar FP16 (ftype == 3)
    if (ftype == 3) {
        // FMOV Hd, #imm8 (0x1ee01000)
        if ((insn & 0x5f201fe0u) == 0x1e201000u) {
            unsigned imm8 = (insn >> 13) & 0xffu;
            uint16_t sgn = (uint16_t)(((imm8 >> 7) & 1u) << 15);
            uint16_t b6 = (uint16_t)((imm8 >> 6) & 1u);
            uint16_t exp = (uint16_t)((((b6 ^ 1u) << 4) | (b6 ? 0x0cu : 0u) | ((imm8 >> 4) & 3u)) << 10);
            uint16_t frac = (uint16_t)((imm8 & 0xfu) << 6);
            uint16_t hr = (uint16_t)(sgn | exp | frac);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
        // 1-source: FMOV/FABS/FNEG/FSQRT/FCVT/FRINT*
        if ((insn & 0x5f207c00u) == 0x1e204000u) {
            unsigned opcode = (insn >> 15) & 0x3fu;
            uint16_t hn;
            memcpy(&hn, s->vreg[rn], 2);
            if (opcode == 0) {
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &hn, 2);
                return 0;
            }
            if (opcode == 1) {
                uint16_t hr = (uint16_t)(hn & 0x7fffu);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &hr, 2);
                return 0;
            }
            if (opcode == 2) {
                uint16_t hr = (uint16_t)(hn ^ 0x8000u);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &hr, 2);
                return 0;
            }
            float x = f16_to_f32(hn);
            if (opcode == 4) { // FCVT Sd, Hn
                uint32_t ur = f32_to_u32(x);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &ur, 4);
                return 0;
            }
            if (opcode == 5) { // FCVT Dd, Hn
                uint64_t ur = f64_to_u64((double)x);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &ur, 8);
                return 0;
            }
            float r;
            switch (opcode) {
            case 3: r = sqrtf(x); break;
            case 8: r = rintf(x); break;
            case 9: r = ceilf(x); break;
            case 10: r = floorf(x); break;
            case 11: r = truncf(x); break;
            case 12: r = roundf(x); break;
            case 14: case 15: r = nearbyintf(x); break;
            default: return 1;
            }
            uint16_t hr = f32_to_f16(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
        // 2-source: FMUL/FDIV/FADD/FSUB/FMAX/FMIN/FMAXNM/FMINNM/FNMUL
        if ((insn & 0x5f200c00u) == 0x1e200800u) {
            unsigned op = (insn >> 12) & 0xfu;
            uint16_t hn, hm;
            memcpy(&hn, s->vreg[rn], 2);
            memcpy(&hm, s->vreg[rm], 2);
            float a = f16_to_f32(hn), bv = f16_to_f32(hm), r = 0.0f;
            if (op == 0) r = a * bv;
            else if (op == 1) r = a / bv;
            else if (op == 2) r = a + bv;
            else if (op == 3) r = a - bv;
            else if (op == 8) r = -(a * bv);
            else if (op == 4 || op == 5) {
                if (isnan(a)) r = a;
                else if (isnan(bv)) r = bv;
                else if (a == 0.0f && bv == 0.0f) r = (op == 4) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 4) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            } else if (op == 6 || op == 7) {
                if (isnan(a) && isnan(bv)) r = a;
                else if (isnan(a)) r = bv;
                else if (isnan(bv)) r = a;
                else if (a == 0.0f && bv == 0.0f) r = (op == 6) ? (signbit(a) ? bv : a) : (signbit(a) ? a : bv);
                else r = (op == 6) ? (a > bv ? a : bv) : (a < bv ? a : bv);
            } else {
                return 1;
            }
            uint16_t hr = f32_to_f16(r);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
        // 3-source: FMADD/FMSUB/FNMADD/FNMSUB
        if ((insn & 0x5f000000u) == 0x1f000000u) {
            unsigned o1 = (insn >> 21) & 1u;
            unsigned o0 = (insn >> 15) & 1u;
            uint16_t hn, hm, ha;
            memcpy(&hn, s->vreg[rn], 2);
            memcpy(&hm, s->vreg[rm], 2);
            memcpy(&ha, s->vreg[ra], 2);
            float fn = f16_to_f32(hn), fm = f16_to_f32(hm), fa = f16_to_f32(ha);
            float res = o1 ? (o0 ? fmaf(fn, fm, -fa) : -fmaf(fn, fm, fa))
                           : (o0 ? fmaf(-fn, fm, fa) : fmaf(fn, fm, fa));
            uint16_t hr = f32_to_f16(res);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
        // FCMP / FCMPE
        if ((insn & 0x5f203c00u) == 0x1e202000u) {
            unsigned is_zero = (insn >> 3) & 1u;
            uint16_t hn, hm = 0;
            memcpy(&hn, s->vreg[rn], 2);
            if (!is_zero) memcpy(&hm, s->vreg[rm], 2);
            float a = f16_to_f32(hn), bv = is_zero ? 0.0f : f16_to_f32(hm);
            if (isnan(a) || isnan(bv)) {
                s->n = 0; s->z = 0; s->c = 1; s->v = 1;
            } else if (a == bv) {
                s->n = 0; s->z = 1; s->c = 1; s->v = 0;
            } else if (a < bv) {
                s->n = 1; s->z = 0; s->c = 0; s->v = 0;
            } else {
                s->n = 0; s->z = 0; s->c = 1; s->v = 0;
            }
            return 0;
        }
        // FCCMP / FCCMPE
        if ((insn & 0x5f200c00u) == 0x1e200400u) {
            unsigned cond = (insn >> 12) & 0xfu;
            unsigned nzcv = insn & 0xfu;
            if (a64_cond_eval(s, cond)) {
                uint16_t hn, hm;
                memcpy(&hn, s->vreg[rn], 2);
                memcpy(&hm, s->vreg[rm], 2);
                float a = f16_to_f32(hn), bv = f16_to_f32(hm);
                if (isnan(a) || isnan(bv)) {
                    s->n = 0; s->z = 0; s->c = 1; s->v = 1;
                } else if (a == bv) {
                    s->n = 0; s->z = 1; s->c = 1; s->v = 0;
                } else if (a < bv) {
                    s->n = 1; s->z = 0; s->c = 0; s->v = 0;
                } else {
                    s->n = 0; s->z = 0; s->c = 1; s->v = 0;
                }
            } else {
                s->n = (nzcv >> 3) & 1u;
                s->z = (nzcv >> 2) & 1u;
                s->c = (nzcv >> 1) & 1u;
                s->v = nzcv & 1u;
            }
            return 0;
        }
        // FCSEL
        if ((insn & 0x5f200c00u) == 0x1e200c00u) {
            unsigned cond = (insn >> 12) & 0xfu;
            uint16_t hr;
            memcpy(&hr, s->vreg[a64_cond_eval(s, cond) ? rn : rm], 2);
            memset(s->vreg[rd], 0, 16);
            memcpy(s->vreg[rd], &hr, 2);
            return 0;
        }
        // FMOV / SCVTF / UCVTF / FCVT* int <-> H
        if ((insn & 0x5f20fc00u) == 0x1e200000u) {
            unsigned sf = (insn >> 31) & 1u;
            unsigned rmode = (insn >> 19) & 3u;
            unsigned opcode = (insn >> 16) & 7u;
            if (rmode == 0 && opcode == 6) { // FMOV Wd/Xd, Hn
                uint16_t hn;
                memcpy(&hn, s->vreg[rn], 2);
                if (rd != 31) s->x[rd] = (uint64_t)hn;
                return 0;
            }
            if (rmode == 0 && opcode == 7) { // FMOV Hd, Wn/Xn
                uint16_t hr = (uint16_t)((rn == 31) ? 0u : s->x[rn]);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &hr, 2);
                return 0;
            }
            if (opcode == 2 || opcode == 3) { // SCVTF / UCVTF
                uint64_t iv = (rn == 31) ? 0 : s->x[rn];
                if (!sf) iv = (uint32_t)iv;
                float r = (opcode == 2) ? (sf ? (float)(int64_t)iv : (float)(int32_t)iv)
                                        : (sf ? (float)iv : (float)(uint32_t)iv);
                uint16_t hr = f32_to_f16(r);
                memset(s->vreg[rd], 0, 16);
                memcpy(s->vreg[rd], &hr, 2);
                return 0;
            }
            if (opcode == 0 || opcode == 1 || (rmode == 0 && (opcode == 4 || opcode == 5))) {
                uint16_t hn;
                memcpy(&hn, s->vreg[rn], 2);
                double x = (double)f16_to_f32(hn);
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
                if (opcode == 0 || opcode == 4) {
                    if (sf) out = x >= 9223372036854775808.0 ? (uint64_t)INT64_MAX : (x < -9223372036854775808.0 ? (uint64_t)INT64_MIN : (uint64_t)(int64_t)x);
                    else out = x >= 2147483648.0 ? (uint32_t)INT32_MAX : (x < -2147483648.0 ? (uint32_t)INT32_MIN : (uint32_t)(int32_t)x);
                } else {
                    if (sf) out = x <= 0.0 ? 0 : (x >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)x);
                    else out = x <= 0.0 ? 0 : (x >= 4294967296.0 ? UINT32_MAX : (uint32_t)x);
                }
                if (rd != 31) s->x[rd] = out;
                return 0;
            }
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

    // AdvSIMD three different (widening & narrowing): SADDL/UADDL(0), SADDW/UADDW(1), SSUBL/USUBL(2), SSUBW/USUBW(3),
    // ADDHN/RADDHN(4), SUBHN/RSUBHN(6), SMLAL/UMLAL(8), SMLSL/UMLSL(10), SMULL/UMULL(12).
    if ((insn & 0x9f200c00u) == 0x0e200000u && size <= 2) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0xfu;
        if (opcode == 4 || opcode == 6) { // ADDHN/RADDHN (4), SUBHN/RSUBHN (6)
            unsigned desize = 1u << size;
            unsigned sesize = desize * 2u;
            unsigned lanes = 8u / desize;
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            unsigned shift = desize * 8u;
            unsigned __int128 rnd = u ? ((unsigned __int128)1 << (shift - 1u)) : 0;
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t a = 0, bv = 0;
                memcpy(&a, s->vreg[rn] + i * sesize, sesize);
                memcpy(&bv, s->vreg[rm] + i * sesize, sesize);
                unsigned __int128 res = (opcode == 4) ? ((unsigned __int128)a + (unsigned __int128)bv + rnd)
                                                      : ((unsigned __int128)a - (unsigned __int128)bv + rnd);
                uint64_t r = (uint64_t)(res >> shift);
                memcpy(dst + base + i * desize, &r, desize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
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
                          (opcode == 27 && !sz1) ||
                          (opcode == 28 && (u == 1 || !sz1)) ||
                          (opcode == 29 && u == 1) ||
                          (opcode == 31 && (u == 0 || !sz1));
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
                    if (opcode == 28 || opcode == 29) {
                        int cond = 0;
                        if (opcode == 28) cond = (u == 0) ? (fa == fb) : (sz1 ? (fa > fb) : (fa >= fb));
                        else cond = sz1 ? (fabsf(fa) > fabsf(fb)) : (fabsf(fa) >= fabsf(fb));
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
                        else if (opcode == 27) {
                            if (u) fr = fa * fb;
                            else fr = ((fa == 0.0f && isinf(fb)) || (isinf(fa) && fb == 0.0f)) ? copysignf(2.0f, fa * fb) : (fa * fb);
                        } else if (u) fr = fa / fb;
                        else if (!sz1) fr = 2.0f - fa * fb;
                        else fr = (3.0f - fa * fb) * 0.5f;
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
                    if (opcode == 28 || opcode == 29) {
                        int cond = 0;
                        if (opcode == 28) cond = (u == 0) ? (fa == fb) : (sz1 ? (fa > fb) : (fa >= fb));
                        else cond = sz1 ? (fabs(fa) > fabs(fb)) : (fabs(fa) >= fabs(fb));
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
                        else if (opcode == 27) {
                            if (u) fr = fa * fb;
                            else fr = ((fa == 0.0 && isinf(fb)) || (isinf(fa) && fb == 0.0)) ? copysign(2.0, fa * fb) : (fa * fb);
                        } else if (u) fr = fa / fb;
                        else if (!sz1) fr = 2.0 - fa * fb;
                        else fr = (3.0 - fa * fb) * 0.5;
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
        } else if (opcode == 0x03) { // SADDLV (u=0) / UADDLV (u=1)
            int64_t sacc = 0;
            uint64_t uacc = 0;
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + i * esize, esize);
                int64_t sv = esize == 1 ? (int8_t)v : esize == 2 ? (int16_t)v : (int32_t)v;
                sacc += sv;
                uacc += v;
            }
            uint64_t res = u ? uacc : (uint64_t)sacc;
            memcpy(dst, &res, esize * 2u);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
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
        // Float compare against #0.0: FCMGT (u=0,op=0x0c), FCMGE (u=1,op=0x0c), FCMEQ (u=0,op=0x0d),
        // FCMLE (u=1,op=0x0d), FCMLT (u=0,op=0x0e), with size bit 1 = 1 (sz = size & 1: 0=F32, 1=F64).
        if ((size & 2u) && (opcode == 0x0cu || opcode == 0x0du || (opcode == 0x0eu && u == 0u))) {
            unsigned sz = size & 1u;
            unsigned fb = sz ? 8u : 4u;
            unsigned flanes = nbytes / fb;
            for (unsigned i = 0; i < flanes; ++i) {
                double dv;
                if (!sz) {
                    uint32_t uv;
                    memcpy(&uv, s->vreg[rn] + i * 4u, 4);
                    dv = (double)u32_to_f32(uv);
                } else {
                    uint64_t uv;
                    memcpy(&uv, s->vreg[rn] + i * 8u, 8);
                    dv = u64_to_f64(uv);
                }
                int cond = 0;
                if (!isnan(dv)) {
                    if (opcode == 0x0cu && !u) cond = dv > 0.0;
                    else if (opcode == 0x0cu && u) cond = dv >= 0.0;
                    else if (opcode == 0x0du && !u) cond = dv == 0.0;
                    else if (opcode == 0x0du && u) cond = dv <= 0.0;
                    else if (opcode == 0x0eu && !u) cond = dv < 0.0;
                }
                uint64_t res = cond ? UINT64_MAX : 0u;
                memcpy(dst + i * fb, &res, fb);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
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
        if (opcode == 26 || opcode == 27 || (opcode == 28 && !(size & 2u))) { // FCVT{N,M,P,Z,A}{S,U} vector
            unsigned sz1 = (size >> 1) & 1u;
            unsigned dbl = size & 1u;
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua, ur = 0;
                    memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                    double dv = (double)u32_to_f32(ua);
                    double x = (opcode == 28) ? round(dv)
                             : (opcode == 26) ? (sz1 ? ceil(dv) : rint(dv))
                                              : (sz1 ? trunc(dv) : floor(dv));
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
                    double dv = u64_to_f64(ua);
                    double x = (opcode == 28) ? round(dv)
                             : (opcode == 26) ? (sz1 ? ceil(dv) : rint(dv))
                                              : (sz1 ? trunc(dv) : floor(dv));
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
        if (u == 0 && size == 0 && opcode == 22) { // FCVTN (q=0) / FCVTN2 (q=1): 4x f32 -> 4x f16
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < 4u; ++i) {
                uint32_t ua;
                memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                uint16_t hr = f32_to_f16(u32_to_f32(ua));
                memcpy(dst + base + i * 2u, &hr, 2);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 0 && size == 0 && opcode == 23) { // FCVTL (q=0) / FCVTL2 (q=1): 4x f16 -> 4x f32
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < 4u; ++i) {
                uint16_t ha;
                memcpy(&ha, s->vreg[rn] + base + i * 2u, 2);
                uint32_t ur = f32_to_u32(f16_to_f32(ha));
                memcpy(dst + i * 4u, &ur, 4);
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
        if (opcode == 29 && (size & 2u)) { // FRECPE (u=0) / FRSQRTE (u=1) vector
            unsigned dbl = size & 1u;
            if (!dbl) {
                unsigned flanes = nbytes / 4u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint32_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 4u, 4);
                    float x = u32_to_f32(ua);
                    float r = u ? (1.0f / sqrtf(x)) : (1.0f / x);
                    uint32_t ur = f32_to_u32(r);
                    memcpy(dst + i * 4u, &ur, 4);
                }
            } else {
                unsigned flanes = nbytes / 8u;
                for (unsigned i = 0; i < flanes; ++i) {
                    uint64_t ua;
                    memcpy(&ua, s->vreg[rn] + i * 8u, 8);
                    double x = u64_to_f64(ua);
                    double r = u ? (1.0 / sqrt(x)) : (1.0 / x);
                    uint64_t ur = f64_to_u64(r);
                    memcpy(dst + i * 8u, &ur, 8);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (u == 1 && opcode == 19 && size <= 2) { // SHLL / SHLL2
            unsigned dst_esize = esize * 2u;
            unsigned lanes = 8u / esize;
            unsigned src_base = q ? 8u : 0u;
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0;
                memcpy(&v, s->vreg[rn] + src_base + i * esize, esize);
                uint64_t r = v << (esize * 8u);
                memcpy(dst + i * dst_esize, &r, dst_esize);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((opcode == 18 || opcode == 20) && size <= 2) { // XTN (u=0,18), SQXTUN (u=1,18), SQXTN (u=0,20), UQXTN (u=1,20)
            unsigned src_esize = esize * 2u;
            unsigned lanes = 8u / esize;
            if (q) memcpy(dst, s->vreg[rd], 8);
            unsigned base = q ? 8u : 0u;
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = 0, r = 0;
                memcpy(&v, s->vreg[rn] + i * src_esize, src_esize);
                if (opcode == 18 && !u) {
                    r = v;
                } else if (opcode == 18 && u) { // SQXTUN: signed -> unsigned sat
                    int64_t sv = src_esize == 2 ? (int16_t)v : src_esize == 4 ? (int32_t)v : (int64_t)v;
                    uint64_t umax = (UINT64_C(1) << (esize * 8u)) - 1u;
                    r = sv < 0 ? 0u : ((uint64_t)sv > umax ? umax : (uint64_t)sv);
                } else if (opcode == 20 && u) { // UQXTN: unsigned -> unsigned sat
                    uint64_t umax = (UINT64_C(1) << (esize * 8u)) - 1u;
                    r = v > umax ? umax : v;
                } else { // SQXTN: signed -> signed sat
                    int64_t sv = src_esize == 2 ? (int16_t)v : src_esize == 4 ? (int32_t)v : (int64_t)v;
                    int64_t smax = (INT64_C(1) << (esize * 8u - 1u)) - 1;
                    int64_t smin = -(INT64_C(1) << (esize * 8u - 1u));
                    if (sv > smax) sv = smax;
                    else if (sv < smin) sv = smin;
                    r = (uint64_t)sv;
                }
                memcpy(dst + base + i * esize, &r, esize);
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

    // AdvSIMD vector/scalar shift by immediate: SHL / USHR / SSHR / SHRN / SCVTF / UCVTF / FCVTZS / FCVTZU
    if ((insn & 0x9f800400u) == 0x0f000400u || (insn & 0xdf800400u) == 0x5f000400u) {
        unsigned is_scalar = (insn >> 28) & 1u;
        unsigned u = (insn >> 29) & 1u;
        unsigned immh = (insn >> 19) & 0xfu;
        unsigned immb = (insn >> 16) & 7u;
        unsigned opcode = (insn >> 11) & 0x1fu;
        if (immh) {
            unsigned esize = (immh & 8u) ? 8u : (immh & 4u) ? 4u : (immh & 2u) ? 2u : 1u;
            unsigned ebits = esize * 8u;
            unsigned imm = (immh << 3) | immb;
            if ((opcode == 28 || opcode == 31) && (esize == 4u || esize == 8u)) {
                // Fixed-point SCVTF/UCVTF (op=28) and FCVTZS/FCVTZU (op=31)
                unsigned fbits = 2u * ebits - imm;
                unsigned lanes = is_scalar ? 1u : (nbytes / esize);
                if (esize == 4u) {
                    for (unsigned i = 0; i < lanes; ++i) {
                        uint32_t v = 0, ur = 0;
                        memcpy(&v, s->vreg[rn] + i * 4u, 4);
                        if (opcode == 28) {
                            double dv = u ? (double)v : (double)(int32_t)v;
                            ur = f32_to_u32((float)ldexp(dv, -(int)fbits));
                        } else {
                            double x = trunc(ldexp((double)u32_to_f32(v), (int)fbits));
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
                        }
                        memcpy(dst + i * 4u, &ur, 4);
                    }
                } else {
                    for (unsigned i = 0; i < lanes; ++i) {
                        uint64_t v = 0, ur = 0;
                        memcpy(&v, s->vreg[rn] + i * 8u, 8);
                        if (opcode == 28) {
                            double dv = u ? (double)v : (double)(int64_t)v;
                            ur = f64_to_u64(ldexp(dv, -(int)fbits));
                        } else {
                            double x = trunc(ldexp(u64_to_f64(v), (int)fbits));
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
                        }
                        memcpy(dst + i * 8u, &ur, 8);
                    }
                }
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            if (!is_scalar && opcode == 20 && immh < 8) { // SSHLL/SSHLL2 (u=0) / USHLL/USHLL2 (u=1)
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
            if (!is_scalar && (opcode >= 16 && opcode <= 19) && immh < 8) {
                // Narrowing right shift:
                //   u=0: SHRN(16), RSHRN(17), SQSHRN(18), SQRSHRN(19)
                //   u=1: SQSHRUN(16), SQRSHRUN(17), UQSHRN(18), UQRSHRN(19)
                unsigned src_esize = esize * 2u;
                unsigned shift = src_esize * 8u - imm;
                unsigned lanes = 8u / esize;
                int round = (opcode & 1u) != 0;
                if (q) memcpy(dst, s->vreg[rd], 8);
                unsigned base = q ? 8u : 0u;
                for (unsigned i = 0; i < lanes; ++i) {
                    uint64_t v = 0, r = 0;
                    memcpy(&v, s->vreg[rn] + i * src_esize, src_esize);
                    if (!u && (opcode == 16 || opcode == 17)) { // SHRN / RSHRN
                        r = (round && shift > 0) ? ((v >> shift) + ((v >> (shift - 1u)) & 1u)) : (v >> shift);
                    } else if (u && (opcode == 18 || opcode == 19)) { // UQSHRN / UQRSHRN
                        uint64_t shv = (round && shift > 0) ? ((v >> shift) + ((v >> (shift - 1u)) & 1u)) : (v >> shift);
                        uint64_t umax = (UINT64_C(1) << (esize * 8u)) - 1u;
                        r = shv > umax ? umax : shv;
                    } else { // signed input: SQSHRN/SQRSHRN (u=0,18/19) or SQSHRUN/SQRSHRUN (u=1,16/17)
                        int64_t sv = src_esize == 2 ? (int16_t)v : src_esize == 4 ? (int32_t)v : (int64_t)v;
                        int64_t shv = (sv >> shift) + (round && shift > 0 ? (int64_t)(((uint64_t)sv >> (shift - 1u)) & 1u) : 0);
                        if (u) {
                            int64_t umax = (INT64_C(1) << (esize * 8u)) - 1;
                            if (shv < 0) shv = 0;
                            else if (shv > umax) shv = umax;
                        } else {
                            int64_t smax = (INT64_C(1) << (esize * 8u - 1u)) - 1;
                            int64_t smin = -(INT64_C(1) << (esize * 8u - 1u));
                            if (shv > smax) shv = smax;
                            else if (shv < smin) shv = smin;
                        }
                        r = (uint64_t)shv;
                    }
                    memcpy(dst + base + i * esize, &r, esize);
                }
                memcpy(s->vreg[rd], dst, 16);
                return 0;
            }
            unsigned lanes = is_scalar ? 1u : (nbytes / esize);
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
        if (!is_scalar && (size == 1 || size == 2) && (opcode == 2 || opcode == 6 || opcode == 10)) {
            // SMLAL/UMLAL (2), SMLSL/UMLSL (6), SMULL/UMULL (10) by element (*2 when q=1)
            unsigned esize = 1u << size;
            unsigned dst_esize = esize * 2u;
            unsigned idx = (size == 1) ? ((h << 2) | (l << 1) | m_bit) : ((h << 1) | l);
            unsigned ireg = (size == 1) ? ((insn >> 16) & 0xfu) : em;
            unsigned lanes = 8u / esize;
            unsigned src_base = q ? 8u : 0u;
            uint64_t ev = 0;
            memcpy(&ev, s->vreg[ireg] + idx * esize, esize);
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t a = 0, dv = 0, prod = 0, r = 0;
                memcpy(&a, s->vreg[rn] + src_base + i * esize, esize);
                memcpy(&dv, s->vreg[rd] + i * dst_esize, dst_esize);
                if (u) {
                    prod = a * ev;
                } else {
                    int64_t sa = (esize == 2) ? (int16_t)a : (int32_t)a;
                    int64_t sb = (esize == 2) ? (int16_t)ev : (int32_t)ev;
                    prod = (uint64_t)(sa * sb);
                }
                if (opcode == 10) r = prod;
                else if (opcode == 2) r = dv + prod;
                else r = dv - prod;
                memcpy(dst + i * dst_esize, &r, dst_esize);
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

    // AdvSIMD scalar two-reg misc float<->int: SCVTF/UCVTF, FCVT{Z,N,M,P,A}{S,U} (0x5e200800)
    if ((insn & 0xdf3e0c00u) == 0x5e200800u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned bit23 = (insn >> 23) & 1u;
        unsigned sz = (insn >> 22) & 1u; // 0=S (32-bit), 1=D (64-bit)
        unsigned op = (insn >> 12) & 0x1fu;
        if (bit23 == 1 && (op == 0x0cu || op == 0x0du || (op == 0x0eu && u == 0u))) {
            double dv;
            if (!sz) {
                uint32_t uv;
                memcpy(&uv, s->vreg[rn], 4);
                dv = (double)u32_to_f32(uv);
            } else {
                uint64_t uv;
                memcpy(&uv, s->vreg[rn], 8);
                dv = u64_to_f64(uv);
            }
            int cond = 0;
            if (!isnan(dv)) {
                if (op == 0x0cu && !u) cond = dv > 0.0;
                else if (op == 0x0cu && u) cond = dv >= 0.0;
                else if (op == 0x0du && !u) cond = dv == 0.0;
                else if (op == 0x0du && u) cond = dv <= 0.0;
                else if (op == 0x0eu && !u) cond = dv < 0.0;
            }
            uint64_t res = cond ? UINT64_MAX : 0u;
            memcpy(dst, &res, sz ? 8u : 4u);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (bit23 == 1 && (op == 0x1du || (op == 0x1fu && u == 0u))) { // FRECPE / FRSQRTE / FRECPX scalar
            if (!sz) {
                uint32_t ua;
                memcpy(&ua, s->vreg[rn], 4);
                float x = u32_to_f32(ua), r;
                if (op == 0x1du) r = u ? (1.0f / sqrtf(x)) : (1.0f / x);
                else {
                    uint32_t sign = ua & 0x80000000u;
                    uint32_t exp = (ua >> 23) & 0xffu;
                    uint32_t ur = (exp == 0xffu) ? ua : (sign | ((exp == 0u ? 0xfeu : (0xffu - exp)) << 23));
                    r = u32_to_f32(ur);
                }
                uint32_t ur = f32_to_u32(r);
                memcpy(dst, &ur, 4);
            } else {
                uint64_t ua;
                memcpy(&ua, s->vreg[rn], 8);
                double x = u64_to_f64(ua), r;
                if (op == 0x1du) r = u ? (1.0 / sqrt(x)) : (1.0 / x);
                else {
                    uint64_t sign = ua & (UINT64_C(1) << 63);
                    uint64_t exp = (ua >> 52) & 0x7ffu;
                    uint64_t ur = (exp == 0x7ffu) ? ua : (sign | ((exp == 0u ? 0x7feu : (0x7ffu - exp)) << 52));
                    r = u64_to_f64(ur);
                }
                uint64_t ur = f64_to_u64(r);
                memcpy(dst, &ur, 8);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if (bit23 == 0 && op == 0x1du) { // SCVTF / UCVTF
            if (!sz) {
                uint32_t iv;
                memcpy(&iv, s->vreg[rn], 4);
                float fv = u ? (float)iv : (float)(int32_t)iv;
                uint32_t ur = f32_to_u32(fv);
                memcpy(dst, &ur, 4);
            } else {
                uint64_t iv;
                memcpy(&iv, s->vreg[rn], 8);
                double dv = u ? (double)iv : (double)(int64_t)iv;
                uint64_t ur = f64_to_u64(dv);
                memcpy(dst, &ur, 8);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((bit23 == 1 && (op == 0x1bu || op == 0x1au)) ||
            (bit23 == 0 && (op == 0x1au || op == 0x1bu || op == 0x1cu))) {
            double dv;
            if (!sz) {
                uint32_t uv;
                memcpy(&uv, s->vreg[rn], 4);
                dv = (double)u32_to_f32(uv);
            } else {
                uint64_t uv;
                memcpy(&uv, s->vreg[rn], 8);
                dv = u64_to_f64(uv);
            }
            double rv = dv;
            if (bit23 == 1 && op == 0x1bu) rv = trunc(dv);        // FCVTZ
            else if (bit23 == 0 && op == 0x1au) rv = rint(dv);    // FCVTN
            else if (bit23 == 0 && op == 0x1bu) rv = floor(dv);   // FCVTM
            else if (bit23 == 1 && op == 0x1au) rv = ceil(dv);    // FCVTP
            else rv = round(dv);                                  // FCVTA
            if (!sz) {
                uint32_t ur = 0;
                if (isnan(rv)) ur = 0;
                else if (u) ur = rv <= 0.0 ? 0u : (rv >= 4294967295.0 ? UINT32_MAX : (uint32_t)rv);
                else ur = rv <= -2147483648.0 ? (uint32_t)INT32_MIN : (rv >= 2147483647.0 ? (uint32_t)INT32_MAX : (uint32_t)(int32_t)rv);
                memcpy(dst, &ur, 4);
            } else {
                uint64_t ur = 0;
                if (isnan(rv)) ur = 0;
                else if (u) ur = rv <= 0.0 ? 0u : (rv >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)rv);
                else ur = rv <= -9223372036854775808.0 ? (uint64_t)INT64_MIN : (rv >= 9223372036854775808.0 ? (uint64_t)INT64_MAX : (uint64_t)(int64_t)rv);
                memcpy(dst, &ur, 8);
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
    }

    // AdvSIMD scalar three-same (0x5e200400): integer (ADD/SUB/CM*/SHL) and float (FABD/FMULX/FCM*/FAC*/FRECPS/FRSQRTS)
    if ((insn & 0xdf200400u) == 0x5e200400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned bit23 = (insn >> 23) & 1u;
        unsigned sz = (insn >> 22) & 1u; // 0=S (32-bit), 1=D (64-bit)
        unsigned op = (insn >> 11) & 0x1fu;
        if (size == 3u && (op == 16 || op == 6 || op == 7 || op == 8 || op == 17)) {
            uint64_t a = 0, bv = 0, r = 0;
            memcpy(&a, s->vreg[rn], 8);
            memcpy(&bv, s->vreg[rm], 8);
            if (op == 16) r = u ? (a - bv) : (a + bv);
            else if (op == 6) r = (u ? (a > bv) : ((int64_t)a > (int64_t)bv)) ? UINT64_MAX : 0u;
            else if (op == 7) r = (u ? (a >= bv) : ((int64_t)a >= (int64_t)bv)) ? UINT64_MAX : 0u;
            else if (op == 17) r = (u ? (a == bv) : ((a & bv) != 0)) ? UINT64_MAX : 0u;
            else { // SSHL / USHL
                int sh = (int)(int8_t)(bv & 0xffu);
                if (sh >= 0) r = (sh >= 64) ? 0u : (a << sh);
                else {
                    int rsh = -sh;
                    if (u) r = (rsh >= 64) ? 0u : (a >> rsh);
                    else r = (uint64_t)(rsh >= 64 ? ((int64_t)a >> 63) : ((int64_t)a >> rsh));
                }
            }
            memcpy(dst, &r, 8);
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
        if ((u == 1 && bit23 == 1 && op == 26) || (u == 0 && bit23 == 0 && op == 27) ||
            (op == 28 && !(u == 0 && bit23 == 1)) || (u == 1 && op == 29) || (u == 0 && op == 31)) {
            double a, bv;
            if (!sz) {
                uint32_t ua, ub;
                memcpy(&ua, s->vreg[rn], 4);
                memcpy(&ub, s->vreg[rm], 4);
                a = (double)u32_to_f32(ua);
                bv = (double)u32_to_f32(ub);
            } else {
                uint64_t ua, ub;
                memcpy(&ua, s->vreg[rn], 8);
                memcpy(&ub, s->vreg[rm], 8);
                a = u64_to_f64(ua);
                bv = u64_to_f64(ub);
            }
            if (op == 28 || op == 29) {
                int cond = 0;
                if (!isnan(a) && !isnan(bv)) {
                    if (op == 28 && !u) cond = a == bv;
                    else if (op == 28 && !bit23) cond = a >= bv;
                    else if (op == 28 && bit23) cond = a > bv;
                    else if (op == 29 && !bit23) cond = fabs(a) >= fabs(bv);
                    else cond = fabs(a) > fabs(bv);
                }
                uint64_t res = cond ? UINT64_MAX : 0u;
                memcpy(dst, &res, sz ? 8u : 4u);
            } else {
                double r;
                if (op == 26) r = fabs(a - bv);
                else if (op == 27) r = ((a == 0.0 && isinf(bv)) || (isinf(a) && bv == 0.0)) ? copysign(2.0, a * bv) : (a * bv);
                else if (!bit23) r = 2.0 - a * bv;
                else r = (3.0 - a * bv) * 0.5;
                if (!sz) {
                    uint32_t ur = f32_to_u32((float)r);
                    memcpy(dst, &ur, 4);
                } else {
                    uint64_t ur = f64_to_u64(r);
                    memcpy(dst, &ur, 8);
                }
            }
            memcpy(s->vreg[rd], dst, 16);
            return 0;
        }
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

    // ARMv8.2-FP16 AdvSIMD vector three-same FP16: 0 Q U 01110 a 1 0 Rm 00 op[2:0] 1 Rn Rd
    if ((insn & 0x9f60c400u) == 0x0e400400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned a_bit = (insn >> 23) & 1u;
        unsigned op = (insn >> 11) & 7u;
        unsigned lanes = q ? 8u : 4u;
        unsigned fpair = (u == 1 && (op == 0 || op == 6 || (op == 2 && !a_bit)));
        for (unsigned i = 0; i < lanes; ++i) {
            uint16_t ha, hb, hd = 0;
            if (fpair) {
                const unsigned char *src = (i < lanes / 2u) ? s->vreg[rn] : s->vreg[rm];
                unsigned pi = (i < lanes / 2u) ? i : (i - lanes / 2u);
                memcpy(&ha, src + (2u * pi) * 2u, 2);
                memcpy(&hb, src + (2u * pi + 1u) * 2u, 2);
            } else {
                memcpy(&ha, s->vreg[rn] + i * 2u, 2);
                memcpy(&hb, s->vreg[rm] + i * 2u, 2);
                memcpy(&hd, s->vreg[rd] + i * 2u, 2);
            }
            float fa = f16_to_f32(ha), fb = f16_to_f32(hb), fd = f16_to_f32(hd), fr = 0.0f;
            uint16_t hr = 0;
            if (op == 4 || op == 5) {
                int cond = 0;
                if (op == 4) cond = (u == 0) ? (fa == fb) : (a_bit ? (fa > fb) : (fa >= fb));
                else cond = a_bit ? (fabsf(fa) > fabsf(fb)) : (fabsf(fa) >= fabsf(fb));
                hr = cond ? UINT16_MAX : 0u;
            } else {
                if (op == 0) { // FMAXNM / FMINNM / FMAXNMP / FMINNMP
                    if (isnan(fa) && isnan(fb)) fr = fa;
                    else if (isnan(fa)) fr = fb;
                    else if (isnan(fb)) fr = fa;
                    else if (fa == 0.0f && fb == 0.0f) fr = !a_bit ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                    else fr = !a_bit ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                } else if (op == 6) { // FMAX / FMIN / FMAXP / FMINP
                    if (isnan(fa)) fr = fa;
                    else if (isnan(fb)) fr = fb;
                    else if (fa == 0.0f && fb == 0.0f) fr = !a_bit ? (signbit(fa) ? fb : fa) : (signbit(fa) ? fa : fb);
                    else fr = !a_bit ? (fa > fb ? fa : fb) : (fa < fb ? fa : fb);
                } else if (op == 1) fr = a_bit ? fmaf(-fa, fb, fd) : fmaf(fa, fb, fd);
                else if (op == 2) fr = u ? (a_bit ? fabsf(fa - fb) : (fa + fb)) : (a_bit ? (fa - fb) : (fa + fb));
                else if (op == 3) {
                    if (u) fr = fa * fb;
                    else fr = ((fa == 0.0f && isinf(fb)) || (isinf(fa) && fb == 0.0f)) ? copysignf(2.0f, fa * fb) : (fa * fb);
                } else if (op == 7) {
                    if (u) fr = fa / fb;
                    else if (!a_bit) fr = 2.0f - fa * fb;
                    else fr = (3.0f - fa * fb) * 0.5f;
                }
                hr = f32_to_f16(fr);
            }
            memcpy(dst + i * 2u, &hr, 2);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // ARMv8.2-FP16 AdvSIMD vector two-reg misc FP16: 0 Q U 01110 a 1 11100 op[4:0] 10 Rn Rd
    if ((insn & 0x9f7e0c00u) == 0x0e780800u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned a_bit = (insn >> 23) & 1u;
        unsigned op = (insn >> 12) & 0x1fu;
        unsigned lanes = q ? 8u : 4u;
        for (unsigned i = 0; i < lanes; ++i) {
            uint16_t ha;
            memcpy(&ha, s->vreg[rn] + i * 2u, 2);
            float fa = f16_to_f32(ha);
            uint16_t hr = 0;
            if (a_bit == 1 && (op == 0x0cu || op == 0x0du || (op == 0x0eu && !u))) {
                int cond = 0;
                if (!isnan(fa)) {
                    if (op == 0x0cu && !u) cond = fa > 0.0f;
                    else if (op == 0x0cu && u) cond = fa >= 0.0f;
                    else if (op == 0x0du && !u) cond = fa == 0.0f;
                    else if (op == 0x0du && u) cond = fa <= 0.0f;
                    else cond = fa < 0.0f;
                }
                hr = cond ? UINT16_MAX : 0u;
            } else if (a_bit == 1 && op == 0x0fu) { // FABS (u=0) / FNEG (u=1)
                hr = u ? (uint16_t)(ha ^ 0x8000u) : (uint16_t)(ha & 0x7fffu);
            } else if (a_bit == 1 && u == 1 && op == 0x1fu) { // FSQRT
                hr = f32_to_f16(sqrtf(fa));
            } else if (a_bit == 1 && op == 0x1du) { // FRECPE / FRSQRTE
                hr = f32_to_f16(u ? (1.0f / sqrtf(fa)) : (1.0f / fa));
            } else if (a_bit == 0 && op == 0x1du) { // SCVTF / UCVTF
                hr = f32_to_f16(u ? (float)ha : (float)(int16_t)ha);
            } else if (op == 0x18u || op == 0x19u) { // FRINT*
                float r;
                if (!u && !a_bit && op == 0x18u) r = rintf(fa);
                else if (!u && a_bit && op == 0x18u) r = floorf(fa);
                else if (!u && !a_bit && op == 0x19u) r = ceilf(fa);
                else if (!u && a_bit && op == 0x19u) r = truncf(fa);
                else if (u && !a_bit && op == 0x18u) r = roundf(fa);
                else r = nearbyintf(fa);
                hr = f32_to_f16(r);
            } else if ((a_bit == 1 && (op == 0x1bu || op == 0x1au)) ||
                       (a_bit == 0 && (op == 0x1au || op == 0x1bu || op == 0x1cu))) { // FCVT*
                float rv = fa;
                if (a_bit == 1 && op == 0x1bu) rv = truncf(fa);
                else if (a_bit == 0 && op == 0x1au) rv = rintf(fa);
                else if (a_bit == 0 && op == 0x1bu) rv = floorf(fa);
                else if (a_bit == 1 && op == 0x1au) rv = ceilf(fa);
                else rv = roundf(fa);
                if (isnan(rv)) hr = 0;
                else if (u) hr = rv <= 0.0f ? 0u : (rv >= 65535.0f ? UINT16_MAX : (uint16_t)rv);
                else hr = rv <= -32768.0f ? (uint16_t)INT16_MIN : (rv >= 32767.0f ? (uint16_t)INT16_MAX : (uint16_t)(int16_t)rv);
            } else {
                return 1;
            }
            memcpy(dst + i * 2u, &hr, 2);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // ARMv8.2 DotProd: SDOT/UDOT vector (0x0e809400) and indexed element (0x0f80e000)
    if ((insn & 0x9fe0fc00u) == 0x0e809400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned lanes = q ? 4u : 2u;
        for (unsigned i = 0; i < lanes; ++i) {
            uint32_t acc = 0;
            memcpy(&acc, s->vreg[rd] + i * 4u, 4);
            for (unsigned k = 0; k < 4u; ++k) {
                uint8_t a = s->vreg[rn][i * 4u + k];
                uint8_t bv = s->vreg[rm][i * 4u + k];
                if (u) acc += (uint32_t)a * (uint32_t)bv;
                else acc += (uint32_t)((int32_t)(int8_t)a * (int32_t)(int8_t)bv);
            }
            memcpy(dst + i * 4u, &acc, 4);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }
    if ((insn & 0x9fc0f400u) == 0x0f80e000u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned l = (insn >> 21) & 1u;
        unsigned h = (insn >> 11) & 1u;
        unsigned idx = (h << 1) | l;
        unsigned em = (insn >> 16) & 0x1fu;
        unsigned lanes = q ? 4u : 2u;
        for (unsigned i = 0; i < lanes; ++i) {
            uint32_t acc = 0;
            memcpy(&acc, s->vreg[rd] + i * 4u, 4);
            for (unsigned k = 0; k < 4u; ++k) {
                uint8_t a = s->vreg[rn][i * 4u + k];
                uint8_t bv = s->vreg[em][idx * 4u + k];
                if (u) acc += (uint32_t)a * (uint32_t)bv;
                else acc += (uint32_t)((int32_t)(int8_t)a * (int32_t)(int8_t)bv);
            }
            memcpy(dst + i * 4u, &acc, 4);
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // ARMv8.2 SHA3: EOR3 (0xce000000), BCAX (0xce200000), RAX1 (0xce608c00), XAR (0xce800000)
    if ((insn & 0xffe08000u) == 0xce000000u) { // EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B
        unsigned ra = (insn >> 10) & 31u;
        for (unsigned i = 0; i < 16u; ++i)
            dst[i] = (uint8_t)(s->vreg[rn][i] ^ s->vreg[rm][i] ^ s->vreg[ra][i]);
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }
    if ((insn & 0xffe08000u) == 0xce200000u) { // BCAX Vd.16B, Vn.16B, Vm.16B, Va.16B
        unsigned ra = (insn >> 10) & 31u;
        for (unsigned i = 0; i < 16u; ++i)
            dst[i] = (uint8_t)(s->vreg[rn][i] ^ (s->vreg[rm][i] & (uint8_t)~s->vreg[ra][i]));
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }
    if ((insn & 0xffe0fc00u) == 0xce608c00u) { // RAX1 Vd.2D, Vn.2D, Vm.2D
        uint64_t n[2], m[2], r[2];
        memcpy(n, s->vreg[rn], 16);
        memcpy(m, s->vreg[rm], 16);
        for (unsigned i = 0; i < 2u; ++i) r[i] = n[i] ^ ((m[i] << 1) | (m[i] >> 63));
        memcpy(s->vreg[rd], r, 16);
        return 0;
    }
    if ((insn & 0xffe00000u) == 0xce800000u) { // XAR Vd.2D, Vn.2D, Vm.2D, #imm6
        unsigned imm6 = (insn >> 10) & 0x3fu;
        uint64_t n[2], m[2], r[2];
        memcpy(n, s->vreg[rn], 16);
        memcpy(m, s->vreg[rm], 16);
        for (unsigned i = 0; i < 2u; ++i) {
            uint64_t x = n[i] ^ m[i];
            r[i] = imm6 ? ((x >> imm6) | (x << (64u - imm6))) : x;
        }
        memcpy(s->vreg[rd], r, 16);
        return 0;
    }

    // ARMv8 Crypto AES: AESE (0x4e284800), AESD (0x4e285800), AESMC (0x4e286800), AESIMC (0x4e287800)
    if ((insn & 0xffffcc00u) == 0x4e284800u) {
        static const uint8_t sbox[256] = {
            0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
            0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
            0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
            0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
            0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
            0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
            0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
            0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
            0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
            0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
            0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
            0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
            0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
            0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
            0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
            0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
        };
        static const uint8_t inv_sbox[256] = {
            0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
            0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
            0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
            0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
            0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
            0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
            0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
            0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
            0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
            0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
            0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
            0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
            0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
            0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
            0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
            0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
        };
        unsigned op = (insn >> 12) & 3u; // 0=AESE, 1=AESD, 2=AESMC, 3=AESIMC
        if (op == 0 || op == 1) {
            uint8_t tmp[16];
            for (unsigned i = 0; i < 16u; ++i) tmp[i] = (uint8_t)(s->vreg[rd][i] ^ s->vreg[rn][i]);
            for (unsigned c = 0; c < 4u; ++c) {
                for (unsigned r = 0; r < 4u; ++r) {
                    unsigned sc = (op == 0) ? ((c + r) & 3u) : ((c + 4u - r) & 3u);
                    uint8_t v = tmp[4u * sc + r];
                    dst[4u * c + r] = (op == 0) ? sbox[v] : inv_sbox[v];
                }
            }
        } else if (op == 2) {
            for (unsigned c = 0; c < 4u; ++c) {
                uint8_t s0 = s->vreg[rn][4u * c + 0u], s1 = s->vreg[rn][4u * c + 1u];
                uint8_t s2 = s->vreg[rn][4u * c + 2u], s3 = s->vreg[rn][4u * c + 3u];
                uint8_t t = (uint8_t)(s0 ^ s1 ^ s2 ^ s3);
                uint8_t x01 = (uint8_t)(s0 ^ s1), x12 = (uint8_t)(s1 ^ s2);
                uint8_t x23 = (uint8_t)(s2 ^ s3), x30 = (uint8_t)(s3 ^ s0);
                x01 = (uint8_t)((x01 << 1) ^ ((x01 & 0x80u) ? 0x1bu : 0u));
                x12 = (uint8_t)((x12 << 1) ^ ((x12 & 0x80u) ? 0x1bu : 0u));
                x23 = (uint8_t)((x23 << 1) ^ ((x23 & 0x80u) ? 0x1bu : 0u));
                x30 = (uint8_t)((x30 << 1) ^ ((x30 & 0x80u) ? 0x1bu : 0u));
                dst[4u * c + 0u] = (uint8_t)(s0 ^ t ^ x01);
                dst[4u * c + 1u] = (uint8_t)(s1 ^ t ^ x12);
                dst[4u * c + 2u] = (uint8_t)(s2 ^ t ^ x23);
                dst[4u * c + 3u] = (uint8_t)(s3 ^ t ^ x30);
            }
        } else {
            for (unsigned c = 0; c < 4u; ++c) {
                uint8_t col[4] = {s->vreg[rn][4u * c + 0u], s->vreg[rn][4u * c + 1u],
                                  s->vreg[rn][4u * c + 2u], s->vreg[rn][4u * c + 3u]};
                static const uint8_t m[4][4] = {
                    {0x0e, 0x0b, 0x0d, 0x09},
                    {0x09, 0x0e, 0x0b, 0x0d},
                    {0x0d, 0x09, 0x0e, 0x0b},
                    {0x0b, 0x0d, 0x09, 0x0e},
                };
                for (unsigned r = 0; r < 4u; ++r) {
                    uint8_t acc = 0;
                    for (unsigned k = 0; k < 4u; ++k) {
                        uint8_t a = col[k], b = m[r][k], p = 0;
                        for (int bit = 0; bit < 8; ++bit) {
                            if (b & 1u) p ^= a;
                            a = (uint8_t)((a << 1) ^ ((a & 0x80u) ? 0x1bu : 0u));
                            b >>= 1;
                        }
                        acc ^= p;
                    }
                    dst[4u * c + r] = acc;
                }
            }
        }
        memcpy(s->vreg[rd], dst, 16);
        return 0;
    }

    // ARMv8 Crypto SHA-256: SHA256SU0 (0x5e282800), SHA256H (0x5e004000), SHA256H2 (0x5e005000), SHA256SU1 (0x5e006000)
    if ((insn & 0xfffffc00u) == 0x5e282800u) { // SHA256SU0 Vd.4S, Vn.4S
        uint32_t d[4], n[4];
        memcpy(d, s->vreg[rd], 16);
        memcpy(n, s->vreg[rn], 16);
        uint32_t t[4] = {d[1], d[2], d[3], n[0]};
        for (unsigned e = 0; e < 4u; ++e) {
            uint32_t x = t[e];
            uint32_t s0 = ((x >> 7) | (x << 25)) ^ ((x >> 18) | (x << 14)) ^ (x >> 3);
            d[e] += s0;
        }
        memcpy(s->vreg[rd], d, 16);
        return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x5e006000u) { // SHA256SU1 Vd.4S, Vn.4S, Vm.4S
        uint32_t d[4], n[4], m[4], r[4];
        memcpy(d, s->vreg[rd], 16);
        memcpy(n, s->vreg[rn], 16);
        memcpy(m, s->vreg[rm], 16);
        uint32_t t0[4] = {n[1], n[2], n[3], m[0]};
        for (unsigned e = 0; e < 2u; ++e) {
            uint32_t x = m[2u + e];
            uint32_t s1 = ((x >> 17) | (x << 15)) ^ ((x >> 19) | (x << 13)) ^ (x >> 10);
            r[e] = d[e] + t0[e] + s1;
        }
        for (unsigned e = 0; e < 2u; ++e) {
            uint32_t x = r[e];
            uint32_t s1 = ((x >> 17) | (x << 15)) ^ ((x >> 19) | (x << 13)) ^ (x >> 10);
            r[2u + e] = d[2u + e] + t0[2u + e] + s1;
        }
        memcpy(s->vreg[rd], r, 16);
        return 0;
    }
    if ((insn & 0xffe0ec00u) == 0x5e004000u) { // SHA256H (bit12=0) / SHA256H2 (bit12=1)
        int is_h2 = (insn & 0x1000u) != 0;
        uint32_t x[4], y[4], w[4];
        if (!is_h2) {
            memcpy(x, s->vreg[rd], 16);
            memcpy(y, s->vreg[rn], 16);
        } else {
            memcpy(x, s->vreg[rn], 16);
            memcpy(y, s->vreg[rd], 16);
        }
        memcpy(w, s->vreg[rm], 16);
        for (unsigned e = 0; e < 4u; ++e) {
            uint32_t ch = (y[0] & y[1]) ^ (~y[0] & y[2]);
            uint32_t maj = (x[0] & x[1]) ^ (x[0] & x[2]) ^ (x[1] & x[2]);
            uint32_t S1 = ((y[0] >> 6) | (y[0] << 26)) ^ ((y[0] >> 11) | (y[0] << 21)) ^ ((y[0] >> 25) | (y[0] << 7));
            uint32_t S0 = ((x[0] >> 2) | (x[0] << 30)) ^ ((x[0] >> 13) | (x[0] << 19)) ^ ((x[0] >> 22) | (x[0] << 10));
            uint32_t t = y[3] + S1 + ch + w[e];
            uint32_t ny0 = x[3] + t;
            uint32_t nx0 = t + S0 + maj;
            y[3] = y[2]; y[2] = y[1]; y[1] = y[0]; y[0] = ny0;
            x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = nx0;
        }
        memcpy(s->vreg[rd], is_h2 ? y : x, 16);
        return 0;
    }

    return 1;
}

static uint64_t helper_amx(void *state, uint64_t insn64, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    AArch64CpuState *s = state;
    if (!s->env || !s->env->amx_read || !s->env->amx_write) return 1;
    if (!s->amx) {
        s->amx = calloc(1, sizeof(AArch64AmxState));
        if (!s->amx) return 1;
    }
    return aarch64_amx_exec((AArch64AmxState *)s->amx, (uint32_t)insn64, s->x,
                            s->env->amx_read, s->env->amx_write, s->env->ctx) == 0 ? 0 : 1;
}

static const IrHelper helper_mrs_def = {"aarch64_mrs", helper_mrs, IR_HELPER_READS_STATE, AARCH64_HELPER_MRS, 1};
static const IrHelper helper_fp_def = {"aarch64_fp_op", helper_fp_op, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                       AARCH64_HELPER_FP_OP, 1};
static const IrHelper helper_simd_def = {"aarch64_simd_op", helper_simd_op,
                                         IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, AARCH64_HELPER_SIMD_OP, 1};
static const IrHelper helper_amx_def = {"aarch64_amx", helper_amx,
                                        IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, AARCH64_HELPER_AMX, 1};

const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT] = {
    [AARCH64_HELPER_MRS] = &helper_mrs_def,
    [AARCH64_HELPER_FP_OP] = &helper_fp_def,
    [AARCH64_HELPER_SIMD_OP] = &helper_simd_def,
    [AARCH64_HELPER_AMX] = &helper_amx_def,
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
    void *prev_amx = s->amx;
    memset(s, 0, sizeof *s);
    if (prev_amx) {
        memset(prev_amx, 0, sizeof(AArch64AmxState));
        s->amx = prev_amx;
    }
    s->env = env;
}

void aarch64_cpu_state_destroy(AArch64CpuState *s) {
    if (!s) return;
    free(s->amx);
    s->amx = NULL;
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
