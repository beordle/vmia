// The AArch64 guest's state and IR helpers (cpu_state.h).

#include "cpu_state.h"
#include "advsimd.h"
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
    case 0xdf06: // CNTVCTSS_EL0 (self-synchronized virtual counter)
    case 0x5f06:
    case 0xe7d6: // S3_4_C15_C10_6: Apple's copy of the counter, which reads without a barrier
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

// The FP and AdvSIMD helpers: `a` holds the instruction word. Both execute any instruction of the
// "Data processing - scalar floating-point and Advanced SIMD" group (advsimd.c); they keep the two
// numbers that code made ahead of time calls them by. Version 2: every encoding, as the Arm ARM
// computes it (version 1 had a subset, without FPCR or FPSR). `b` is the features of Armv8.2 that the
// guest has (AARCH64_FEATURE_*).
static uint64_t helper_fp_op(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)c;
    return (uint64_t)aarch64_advsimd_exec(state, (uint32_t)insn, (unsigned)b);
}

static uint64_t helper_simd_op(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)c;
    return (uint64_t)aarch64_advsimd_exec(state, (uint32_t)insn, (unsigned)b);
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

// The matrix coprocessor's instructions (amx.h). A helper never faults (IrHelper), so their memory
// goes through the scratch: the block loads it before the first helper is called, and stores what the
// second one left there.
typedef struct {
    AArch64CpuState *s;
    uint64_t base;
} AmxMemory;
static int amx_scratch_read(void *ctx, uint64_t addr, void *dst, size_t len) {
    const AmxMemory *m = ctx;
    if (addr - m->base > sizeof m->s->scratch - len) return -1;
    memcpy(dst, m->s->scratch + (addr - m->base), len);
    return 0;
}
static int amx_scratch_write(void *ctx, uint64_t addr, const void *src, size_t len) {
    const AmxMemory *m = ctx;
    if (addr - m->base > sizeof m->s->scratch - len) return -1;
    memcpy(m->s->scratch + (addr - m->base), src, len);
    return 0;
}
static uint64_t helper_amx(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    AArch64CpuState *s = state;
    unsigned rt = (unsigned)insn & 31u;
    if (!s->amx) s->amx = calloc(1, sizeof *s->amx);
    if (!s->amx) return 1;
    AmxMemory memory = {s, (rt < 31u ? s->x[rt] : 0) & AARCH64_AMX_ADDRESS};
    return aarch64_amx_exec(s->amx, (uint32_t)insn, s->x, amx_scratch_read, amx_scratch_write, &memory) != 0;
}

static const IrHelper helper_mrs_def = {"aarch64_mrs", helper_mrs, IR_HELPER_READS_STATE, AARCH64_HELPER_MRS, 1, NULL, NULL, NULL, 0};
const IrHelper aarch64_helper_fp_op = {"aarch64_fp_op", helper_fp_op, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                       AARCH64_HELPER_FP_OP, 2, NULL, NULL, NULL, 0};
const IrHelper aarch64_helper_simd_op = {"aarch64_simd_op", helper_simd_op,
                                         IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, AARCH64_HELPER_SIMD_OP, 2, NULL, NULL, NULL, 0};

const IrHelper aarch64_helper_crc32 = {"aarch64_crc32", helper_crc32, 0, AARCH64_HELPER_CRC32, 1, NULL, NULL, NULL, 0};

static const IrHelper helper_amx_def = {"aarch64_amx", helper_amx, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                        AARCH64_HELPER_AMX, 1, NULL, NULL, NULL, 0};
static const IrHelper helper_amx_store_def = {"aarch64_amx_store", helper_amx,
                                              IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH,
                                              AARCH64_HELPER_AMX_STORE, 1, NULL, NULL, NULL, 0};

const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT] = {
    [AARCH64_HELPER_MRS] = &helper_mrs_def,
    [AARCH64_HELPER_FP_OP] = &aarch64_helper_fp_op,
    [AARCH64_HELPER_SIMD_OP] = &aarch64_helper_simd_op,
    [AARCH64_HELPER_CRC32] = &aarch64_helper_crc32,
    [AARCH64_HELPER_AMX] = &helper_amx_def,
    [AARCH64_HELPER_AMX_STORE] = &helper_amx_store_def,
};

// The vector floating point a back end may run itself, guarded (IrSimdCall, ir.h), of 2S, 4S and 2D
// (Arm ARM, "Advanced SIMD three same", "two-register miscellaneous", "vector x indexed element",
// "shift by immediate"): FADD, FSUB, FMUL, FMULX, FDIV, FMLA, FMLS, FMAX, FMIN, FMAXNM, FMINNM,
// FCMEQ, FCMGE, FCMGT (and against zero, with FCMLE and FCMLT); FMUL, FMULX, FMLA and FMLS by
// element; SCVTF, UCVTF, FCVTZS and FCVTZU of 32-bit lanes, integer and fixed-point. Their results
// are the host's only under FPCR's defaults (round to nearest, no FZ, no DN, no trap enabled) and,
// where they round, when FPSR.IXC is already set: an inexact result raises nothing new then; the
// back end's guard rules out operands and results that would raise any other flag (NaNs,
// infinities, subnormals, overflow, underflow, a zero divisor). FMULX differs from FMUL only for
// an infinity times a zero, which the guard rules out. The maximum and minimum of numbers neither
// round nor raise a flag when FZ is clear (no input is flushed): they need no FPSR.IXC.
enum { FPCR_DEFAULTS = 0x03c09f00u, FPCR_FZ = 1u << 24, FPCR_FZ16 = 1u << 19, FPCR_AHP = 1u << 26, FPSR_IXC = 0x10u };

// The scalar floating point a back end may run itself (Arm ARM, "Floating-point data-processing
// (1 source)", "(2 source)", "(3 source)", "Conversion between floating-point and integer"), single
// and double precision: FMADD, FMSUB, FNMADD, FNMSUB; FMUL, FDIV, FADD, FSUB, FNMUL, FMAX, FMIN,
// FMAXNM, FMINNM; FSQRT, FRINTN, FRINTP, FRINTM, FRINTZ, FRINTA, FRINTX, FRINTI; FCVT{N,P,M,Z,A}{S,U}
// to a W or X register, UCVTF from an X register. (lift.c lowers some of these words to IR itself
// and never calls the helper for them: FMUL, FDIV, FADD, FSUB, FSQRT, FCVTZS; they reach here from
// AArch32's VFP, arch/aarch32/vfp.c. It lowers SCVTF and UCVTF from a W register too, which are
// therefore not described.) Lane 0 of Vd is the result and the rest of Vd is zero (zero_rest).
// What rounds under FPCR needs its defaults and FPSR.IXC already set, as the vector forms do, or
// a result that is exact (exact_ok). What rounds as its own word says (FRINTN and the rest but FRINTX and FRINTI;
// the conversions to an integer) does not read RMode, and raises nothing for a number but, the
// conversions, an inexact: only FZ must be clear (a flushed operand is another value, and IDC).
// FRINTX is FRINTI with the inexact raised: FPSR.IXC must be set already. A back end's own guard
// sends NaNs, and results that raise another flag, to the helper.
static int scalar_fp_call(uint32_t insn, unsigned features, IrSimdCall *out) {
    enum { FPCR_ROUNDS = 0x00c00000u }; // RMode
    unsigned ftype = (insn >> 22) & 3u, rm = (insn >> 16) & 31u, rn = (insn >> 5) & 31u, rd = insn & 31u;
    if (ftype == 3u) { // half precision (FP16)
        if ((insn & 0xff207c00u) == 0x1e204000u) { // FCVT Sd/Dd, Hn (1 source, opc 4=S, 5=D; baseline ARMv8.0)
            unsigned opcode = (insn >> 15) & 0x3fu;
            if (opcode == 4u || opcode == 5u) {
                *out = (IrSimdCall){.op = IR_SIMD_FP16,
                                    .dst = AARCH64_SLOT_VREG(rd),
                                    .lhs = AARCH64_SLOT_VREG(rd),
                                    .src = AARCH64_SLOT_VREG(rn),
                                    .control = AARCH64_SLOT_FPCR,
                                    .mask = FPCR_DEFAULTS | FPCR_AHP | FPCR_FZ16,
                                    .expected = 0,
                                    .sha_kind = opcode == 5u ? IR_F16_SCALAR_TO_F64 : IR_F16_SCALAR_TO_F32};
                return 1;
            }
        } else if ((features & AARCH64_FEATURE_FP16) && (insn & 0xff20fc07u) == 0x1e202000u) { // FCMP/FCMPE Hn, Hm | #0.0
            *out = (IrSimdCall){.op = IR_SIMD_FP16,
                                .dst = AARCH64_SLOT_N,
                                .lhs = AARCH64_SLOT_VREG(rn),
                                .src = AARCH64_SLOT_VREG(rm),
                                .rhs_zero = (uint8_t)((insn >> 3) & 1u),
                                .control = AARCH64_SLOT_FPCR,
                                .mask = FPCR_AHP | FPCR_FZ16,
                                .expected = 0,
                                .sha_kind = IR_F16_SCALAR_CMP};
            return 1;
        }
        return 0;
    }
    if (ftype > 1u) return 0;
    IrSimdCall v = {.dst = AARCH64_SLOT_VREG(rd), .lhs = AARCH64_SLOT_VREG(rn), .src = AARCH64_SLOT_VREG(rm),
                    .control = AARCH64_SLOT_FPCR, .mask = FPCR_DEFAULTS, .expected = 0,
                    .scalar = 1, .zero_rest = 1, .lane64 = (uint8_t)ftype};
    int rounds = 1;
    if ((insn & 0xff000000u) == 0x1f000000u) { // 3 source: Vd = +-Va +- Vn * Vm, fused
        static const uint8_t kinds[4] = {0, 2, 3, 1}; // FMADD, FMSUB, FNMADD, FNMSUB (o1:o0)
        v.op = IR_SIMD_FMA;
        v.fma_order = 2;
        v.fma_kind = kinds[((insn >> 20) & 2u) | ((insn >> 15) & 1u)];
        v.mask_reg = AARCH64_SLOT_VREG(rn);
        v.lhs = AARCH64_SLOT_VREG((insn >> 10) & 31u);
    } else if ((insn & 0xff200c00u) == 0x1e200800u) { // 2 source
        unsigned opcode = (insn >> 12) & 0xfu;
        static const IrSimdOp ops[9] = {IR_SIMD_MUL, IR_SIMD_DIV, IR_SIMD_ADD, IR_SIMD_SUB, IR_SIMD_MAX,
                                        IR_SIMD_MIN, IR_SIMD_MAX, IR_SIMD_MIN, IR_SIMD_MUL};
        if (opcode > 8u) return 0;
        v.op = ops[opcode];
        v.negate = opcode == 8u; // FNMUL
        if (opcode >= 4u && opcode <= 7u) { // of numbers FMAXNM and FMINNM are FMAX and FMIN
            v.signed_zero = 1;
            v.mask = FPCR_FZ;
            rounds = 0;
        }
    } else if ((insn & 0xff207c00u) == 0x1e204000u) { // 1 source
        unsigned opcode = (insn >> 15) & 0x3fu;
        v.src = v.lhs;
        v.lhs = v.dst;
        if (opcode == 3u) {
            v.op = IR_SIMD_SQRT;
        } else if (opcode >= 8u && opcode <= 15u && opcode != 13u) {
            static const uint8_t modes[8] = {IR_ROUND_NEAREST_EVEN, IR_ROUND_UP, IR_ROUND_DOWN, IR_ROUND_ZERO,
                                             IR_ROUND_NEAREST_AWAY, 0, IR_ROUND_NEAREST_EVEN, IR_ROUND_NEAREST_EVEN};
            v.op = IR_SIMD_ROUND;
            v.round_mode = modes[opcode - 8u];
            v.mask = opcode >= 14u ? FPCR_FZ | FPCR_ROUNDS : FPCR_FZ; // FRINTX, FRINTI: FPCR's mode
            rounds = opcode == 14u;
        } else {
            return 0;
        }
    } else if ((insn & 0x7f200000u) == 0x1e000000u) { // conversion between floating point and fixed point
        unsigned sf = insn >> 31, rmode = (insn >> 19) & 3u, opcode = (insn >> 16) & 7u;
        unsigned scale = (insn >> 10) & 0x3fu;
        if (rn == 31u || (!sf && scale < 32u)) return 0;
        if (rmode == 0u && (opcode == 2u || opcode == 3u)) { // SCVTF, UCVTF (fixed point)
            v.op = IR_SIMD_FROM_INT;
            v.int64 = (uint8_t)sf;
            v.int_unsigned = (uint8_t)(opcode == 3u);
            v.fbits = (uint8_t)(64u - scale);
            v.src = AARCH64_SLOT_X(rn);
            v.lhs = v.dst;
        } else {
            return 0;
        }
    } else if ((insn & 0x7f20fc00u) == 0x1e200000u) { // conversion between floating point and integer
        unsigned sf = insn >> 31, rmode = (insn >> 19) & 3u, opcode = (insn >> 16) & 7u;
        if (rd == 31u || rn == 31u) return 0; // the zero register has no slot
        v.int64 = (uint8_t)sf;
        v.int_unsigned = (uint8_t)(opcode & 1u);
        if (opcode <= 1u || (rmode == 0u && (opcode == 4u || opcode == 5u))) { // FCVT{N,P,M,Z}{S,U}, FCVTA{S,U}
            static const uint8_t modes[4] = {IR_ROUND_NEAREST_EVEN, IR_ROUND_UP, IR_ROUND_DOWN, IR_ROUND_ZERO};
            v.op = IR_SIMD_TO_INT;
            v.round_mode = opcode >= 4u ? IR_ROUND_NEAREST_AWAY : modes[rmode];
            v.truncate = v.round_mode == IR_ROUND_ZERO;
            v.dst = AARCH64_SLOT_X(rd);
            v.src = v.lhs;
            v.lhs = v.dst;
            v.mask = FPCR_FZ;
        } else if (rmode == 0u && opcode == 3u && sf) { // UCVTF from an X register
            v.op = IR_SIMD_FROM_INT;
            v.src = AARCH64_SLOT_X(rn);
            v.lhs = v.dst;
        } else {
            return 0;
        }
    } else {
        return 0;
    }
    if (rounds) {
        v.control2 = AARCH64_SLOT_FPSR;
        v.mask2 = FPSR_IXC;
        v.expected2 = FPSR_IXC;
        v.exact_ok = 1; // an exact result raises nothing either
    }
    *out = v;
    return 1;
}

int aarch64_simd_call(uint16_t id, uint64_t a, uint64_t b, uint64_t c, IrSimdCall *out) {
    (void)c;
    if (id == AARCH64_HELPER_FP_OP) return scalar_fp_call((uint32_t)a, (unsigned)b, out);
    if (id != AARCH64_HELPER_SIMD_OP) return 0;
    uint32_t insn = (uint32_t)a;
    unsigned q = (insn >> 30) & 1u, u = (insn >> 29) & 1u, hi = (insn >> 23) & 1u, sz = (insn >> 22) & 1u;
    unsigned rm = (insn >> 16) & 31u, rn = (insn >> 5) & 31u, rd = insn & 31u;
    // AES single-round instructions: AESE(4), AESD(5), AESMC(6), AESIMC(7). Exact, no guard.
    if ((insn & 0xffffcc00u) == 0x4e284800u) {
        unsigned op2 = (insn >> 12) & 3u;
        static const uint8_t kinds[4] = {5u, 6u, 7u, 4u}; // AESE, AESD, AESMC, AESIMC
        *out = (IrSimdCall){.op = IR_SIMD_AES, .dst = AARCH64_SLOT_VREG(rd), .lhs = AARCH64_SLOT_VREG(rd),
                            .src = AARCH64_SLOT_VREG(rn), .aes_kind = kinds[op2]};
        return 1;
    }
    // SHA256H, SHA256H2, SHA256SU1 ("Cryptographic three-register SHA", opcode 4..6) and SHA256SU0
    // ("Cryptographic two-register SHA", opcode 2): exact, no guard (IR_SIMD_SHA256, ir.h).
    if ((insn & 0xffe08c00u) == 0x5e000000u || (insn & 0xfffffc00u) == 0x5e282800u) {
        unsigned opcode = (insn >> 12) & 7u;
        IrSimdCall v = {.op = IR_SIMD_SHA256, .dst = AARCH64_SLOT_VREG(rd), .lhs = AARCH64_SLOT_VREG(rn),
                        .src = AARCH64_SLOT_VREG(rm)};
        if (insn & 0x00200000u) {
            v.sha_kind = IR_SHA256_SU0;
            v.src = v.lhs;
        } else if (opcode >= 4 && opcode <= 6) {
            static const uint8_t kinds[3] = {IR_SHA256_HASH, IR_SHA256_HASH2, IR_SHA256_SU1};
            v.sha_kind = kinds[opcode - 4];
        } else {
            return 0;
        }
        *out = v;
        return 1;
    }
    IrSimdCall v = {.dst = AARCH64_SLOT_VREG(rd), .lhs = AARCH64_SLOT_VREG(rn), .src = AARCH64_SLOT_VREG(rm),
                    .control = AARCH64_SLOT_FPCR, .mask = FPCR_DEFAULTS, .expected = 0,
                    .lane64 = (uint8_t)sz, .half = (uint8_t)!q};
    int rounds = 1;
    if ((insn & 0x9f200400u) == 0x0e200400u) { // three same, floating point: opcode 11xxx
        unsigned opcode = (insn >> 11) & 0x1fu;
        if (!u && !hi && opcode == 0x1au) v.op = IR_SIMD_ADD;
        else if (!u && hi && opcode == 0x1au) v.op = IR_SIMD_SUB;
        else if (!hi && opcode == 0x1bu) v.op = IR_SIMD_MUL; // FMUL (U 1), FMULX (U 0)
        else if (u && !hi && opcode == 0x1fu) v.op = IR_SIMD_DIV;
        else if (!u && opcode == 0x19u) { // FMLA (a 0), FMLS (a 1): Vd = Vd +- Vn * Vm, fused
            v.op = IR_SIMD_FMA;
            v.mask_reg = v.lhs;
            v.lhs = v.dst;
            v.fma_order = 2; // dst = mask_reg * src + dst
            v.fma_kind = hi ? 2 : 0; // FMLS: -(Vn * Vm) + Vd
        } else if (!u && (opcode == 0x18u || opcode == 0x1eu)) { // FMAXNM, FMINNM, FMAX, FMIN (a 1: min)
            v.op = hi ? IR_SIMD_MIN : IR_SIMD_MAX;
            v.signed_zero = 1;
            v.mask = FPCR_FZ;
            rounds = 0;
        } else if (opcode == 0x1cu && !(hi && !u)) { // FCMEQ (U 0), FCMGE (U 1), FCMGT (U 1, a 1)
            v.op = IR_SIMD_CMP;
            v.predicate = !u ? 0 : hi ? 6 : 5; // EQ, NLE (>), NLT (>=) on ordered operands
            rounds = 0;
        } else {
            return 0;
        }
    } else if ((insn & 0x9f3e0c00u) == 0x0e200800u) { // two-register miscellaneous
        unsigned opcode = (insn >> 12) & 0x1fu;
        v.src = v.lhs;
        if (hi && (opcode == 0x0cu || opcode == 0x0du || (opcode == 0x0eu && !u))) {
            // FCMGT, FCMGE (U 1) #0; FCMEQ, FCMLE (U 1) #0; FCMLT #0
            static const uint8_t pred[3][2] = {{6, 5}, {0, 2}, {1, 1}};
            v.op = IR_SIMD_CMP;
            v.rhs_zero = 1;
            v.predicate = pred[opcode - 0x0cu][u];
            rounds = 0;
        } else if (!hi && opcode == 0x1du && !sz) { // SCVTF (U 0), UCVTF (U 1) (vector, integer), 32-bit lanes
            v.op = IR_SIMD_FROM_INT;
            v.int_unsigned = (uint8_t)u;
            v.lhs = v.dst;
        } else if (hi && opcode == 0x1bu && !sz) { // FCVTZS (U 0), FCVTZU (U 1) (vector, integer), 32-bit lanes
            v.op = IR_SIMD_TO_INT;
            v.truncate = 1;
            v.int_unsigned = (uint8_t)u;
            v.lhs = v.dst;
        } else if (!u && !hi && !sz && (opcode == 0x16u || opcode == 0x17u)) {
            // FCVTN/FCVTN2 (0x16): 4S -> 4H/8H; FCVTL/FCVTL2 (0x17): 4H/8H -> 4S
            v.op = IR_SIMD_FP16;
            v.lhs = v.dst;
            v.mask = FPCR_DEFAULTS | FPCR_AHP | FPCR_FZ16;
            v.half = 0;
            if (opcode == 0x17u) {
                v.sha_kind = q ? IR_F16_VEC_TO_F32_HI : IR_F16_VEC_TO_F32_LO;
                rounds = 0;
            } else {
                v.sha_kind = q ? IR_F16_VEC_FROM_F32_HI : IR_F16_VEC_FROM_F32_LO;
                rounds = 1;
            }
        } else if (opcode == 0x18u || opcode == 0x19u) {
            // FRINTN (0x18), FRINTM (0x19), FRINTP (0x38), FRINTZ (0x39),
            // FRINTA (0x58), FRINTX (0x59), FRINTI (0x79)
            unsigned key = (u << 6) | (hi << 5) | opcode;
            v.op = IR_SIMD_ROUND;
            v.lhs = v.dst;
            v.mask = FPCR_FZ;
            rounds = 0;
            switch (key) {
            case 0x18u: v.round_mode = IR_ROUND_NEAREST_EVEN; break;
            case 0x19u: v.round_mode = IR_ROUND_DOWN; break;
            case 0x38u: v.round_mode = IR_ROUND_UP; break;
            case 0x39u: v.round_mode = IR_ROUND_ZERO; break;
            case 0x58u: v.round_mode = IR_ROUND_NEAREST_AWAY; break;
            case 0x59u: v.round_mode = IR_ROUND_NEAREST_EVEN; v.mask = FPCR_FZ | 0x00c00000u; rounds = 1; break;
            case 0x79u: v.round_mode = IR_ROUND_NEAREST_EVEN; v.mask = FPCR_FZ | 0x00c00000u; break;
            default: return 0;
            }
        } else {
            return 0;
        }
    } else if ((insn & 0x9f000400u) == 0x0f000000u && hi) { // vector x indexed element, single or double
        unsigned opcode = (insn >> 12) & 0xfu, l = (insn >> 21) & 1u, h = (insn >> 11) & 1u;
        if (sz && l) return 0;
        v.src = AARCH64_SLOT_VREG(rm); // M:Rm, the whole register whatever Q
        v.src_lane = (uint8_t)(1u + (sz ? h : (h << 1) | l));
        if (opcode == 9u) { // FMUL (U 0), FMULX (U 1)
            v.op = IR_SIMD_MUL;
        } else if (!u && (opcode == 1u || opcode == 5u)) { // FMLA, FMLS
            v.op = IR_SIMD_FMA;
            v.mask_reg = v.lhs;
            v.lhs = v.dst;
            v.fma_order = 2;
            v.fma_kind = opcode == 5u ? 2 : 0;
        } else {
            return 0;
        }
    } else if ((insn & 0x9fe00400u) == 0x0f200400u) { // shift by immediate, immh 01xx: 32-bit lanes
        unsigned opcode = (insn >> 11) & 0x1fu, fbits = 32u - ((insn >> 16) & 0x1fu); // 64 - immh:immb: 1..32
        v.src = v.lhs;
        v.lhs = v.dst;
        v.lane64 = 0;
        v.fbits = (uint8_t)fbits;
        v.int_unsigned = (uint8_t)u;
        if (opcode == 0x1cu) { // SCVTF, UCVTF (vector, fixed-point)
            v.op = IR_SIMD_FROM_INT;
        } else if (opcode == 0x1fu) { // FCVTZS, FCVTZU (vector, fixed-point)
            v.op = IR_SIMD_TO_INT;
            v.truncate = 1;
        } else {
            return 0;
        }
        sz = 0;
    } else {
        return 0;
    }
    if (sz && !q) return 0; // .1D: unallocated for these
    if (rounds) {
        v.control2 = AARCH64_SLOT_FPSR;
        v.mask2 = FPSR_IXC;
        v.expected2 = FPSR_IXC;
    }
    *out = v;
    return 1;
}

const IrGuest aarch64_ir_guest = {
    .name = "aarch64",
    .state_size = sizeof(AArch64CpuState),
    .pc_offset = AARCH64_SLOT_PC,
    .slot_name = slot_name,
    .scratch_offset = AARCH64_SLOT_SCRATCH,
    .scratch_size = sizeof(((AArch64CpuState *)0)->scratch),
    .flags_offset = AARCH64_SLOT_N,
    .flags_size = 4u * sizeof(uint32_t),
    .flags_bool = 1, // n, z, c, v hold 0 or 1: aarch64_cpu_state_load and the helpers write nothing else
    .helpers = aarch64_ir_helpers,
    .helper_count = AARCH64_HELPER_COUNT,
    .simd_call = aarch64_simd_call,
    .pinned_offsets = {AARCH64_SLOT_SP, AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(30)},
    .pinned_count = 4,
    .vpinned_offsets = {AARCH64_SLOT_VREG(0), AARCH64_SLOT_VREG(1), AARCH64_SLOT_VREG(2), AARCH64_SLOT_VREG(3),
                        AARCH64_SLOT_VREG(4), AARCH64_SLOT_VREG(5), AARCH64_SLOT_VREG(6), AARCH64_SLOT_VREG(7)},
    .vpinned_count = 8,
    .stack_offsets = {AARCH64_SLOT_SP, AARCH64_SLOT_X(29)},
    .stack_offset_count = 2,
    .syscall_number_offset = AARCH64_SLOT_X(8),
    .syscall_result_offset = AARCH64_SLOT_X(0),
    .syscall_argument_offsets = {AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(2),
                                 AARCH64_SLOT_X(3), AARCH64_SLOT_X(4), AARCH64_SLOT_X(5)},
    .syscall_argument_count = 6,
    .code_sync_offset = AARCH64_SLOT_SYNC_NLO,
};
_Static_assert(AARCH64_SLOT_SYNC_HI == AARCH64_SLOT_SYNC_NLO + 8u, "IrGuest.code_sync_offset names two i64");
_Static_assert(AARCH64_SLOT_V + sizeof(uint32_t) == AARCH64_SLOT_N + 4u * sizeof(uint32_t),
               "NZCV flag slots are one contiguous span");

void aarch64_cpu_state_init(AArch64CpuState *s, const AArch64CpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->env = env;
}

void aarch64_cpu_state_destroy(AArch64CpuState *s) {
    free(s->amx);
    s->amx = NULL;
}

void aarch64_cpu_state_set_env(AArch64CpuState *s, const AArch64CpuEnv *env) { s->env = env; }

// The AArch32 CPSR bits (arm64 Linux's compat_psr): mode User with PSR_MODE32_BIT, T, Q, GE and
// ITSTATE split in two.
enum {
    A32_PSR_USR = 0x10u,
    A32_PSR_T = 1u << 5,
    A32_PSR_Q = 1u << 27,
};

uint64_t aarch64_cpu_state_pstate(const AArch64CpuState *s) {
    uint64_t nzcv = (s->n ? AARCH64_FLAG_N : 0) | (s->z ? AARCH64_FLAG_Z : 0) |
                    (s->c ? AARCH64_FLAG_C : 0) | (s->v ? AARCH64_FLAG_V : 0);
    if (!s->aarch32) return nzcv;
    uint32_t it = (uint32_t)(s->pc >> 32) & 0xffu;
    return nzcv | A32_PSR_USR | ((s->pc & 1u) ? A32_PSR_T : 0) | (s->q ? A32_PSR_Q : 0) |
           (uint64_t)(s->ge & 0xfu) << 16 | (uint64_t)(it & 3u) << 25 | (uint64_t)(it >> 2) << 10;
}

void aarch64_cpu_state_set_pstate(AArch64CpuState *s, uint64_t pstate) {
    s->n = (pstate & AARCH64_FLAG_N) != 0;
    s->z = (pstate & AARCH64_FLAG_Z) != 0;
    s->c = (pstate & AARCH64_FLAG_C) != 0;
    s->v = (pstate & AARCH64_FLAG_V) != 0;
    if (s->aarch32) {
        s->q = (pstate & A32_PSR_Q) != 0;
        s->ge = (uint32_t)(pstate >> 16) & 0xfu;
    }
}

void aarch64_cpu_state_save(const AArch64CpuState *s, GuestContext *ctx) {
    memcpy(ctx->x, s->x, sizeof s->x);
    ctx->sp = s->sp;
    ctx->pc = s->aarch32 ? (uint64_t)((uint32_t)s->pc & ~1u) : s->pc;
    ctx->pstate = aarch64_cpu_state_pstate(s);
    ctx->fpcr = s->fpcr;
    ctx->fpsr = s->fpsr;
    if (ctx->v) memcpy(ctx->v, s->vreg, GUEST_AARCH64_VECTOR_BYTES);
}

void aarch64_cpu_state_load(AArch64CpuState *s, const GuestContext *ctx) {
    memcpy(s->x, ctx->x, sizeof s->x);
    s->sp = ctx->sp;
    s->aarch32 = (ctx->pstate & A32_PSR_USR) != 0; // PSR_MODE32_BIT
    if (s->aarch32) {
        // The key of arch/aarch32/lift.h: the address, T in bit 0, ITSTATE in bits 32..39.
        uint32_t it = (uint32_t)((ctx->pstate >> 25) & 3u) | (uint32_t)((ctx->pstate >> 10) & 0x3fu) << 2;
        int thumb = (ctx->pstate & A32_PSR_T) != 0;
        // An A32 address with bit 1 set stays so: its block is a PC alignment fault.
        s->pc = ((uint32_t)ctx->pc & ~1u) | (thumb ? 1u | (uint64_t)it << 32 : 0);
    } else {
        s->pc = ctx->pc;
    }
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
