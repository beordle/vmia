// The AArch32 guest's IR description and helpers (lift.h): AArch64CpuState under AArch32's names.

#include "lift.h"
#include "../aarch64/advsimd.h"
#include "../aarch64/cpu_state.h"

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[15] = {"r0", "r1", "r2", "r3", "r4",  "r5",  "r6", "r7",
                                        "r8", "r9", "r10", "r11", "r12", "sp", "lr"};
    if (offset - AARCH64_SLOT_X(0) < 15u * 8u && (offset - AARCH64_SLOT_X(0)) % 8u == 0)
        return gpr[(offset - AARCH64_SLOT_X(0)) / 8u];
    switch (offset) {
    case AARCH64_SLOT_PC: return "pc";
    case AARCH64_SLOT_N: return "n";
    case AARCH64_SLOT_Z: return "z";
    case AARCH64_SLOT_C: return "c";
    case AARCH64_SLOT_V: return "v";
    case AARCH64_SLOT_GE: return "ge";
    case AARCH64_SLOT_Q: return "q";
    case AARCH64_SLOT_TPIDR: return "tpidrurw";
    case AARCH64_SLOT_TPIDRRO: return "tpidruro";
    case AARCH64_SLOT_EXCL_ADDR: return "excl_addr";
    case AARCH64_SLOT_EXCL_SIZE: return "excl_size";
    case AARCH64_SLOT_SCRATCH: return "scratch";
    default: return NULL;
    }
}

// ---- The DSP helper -------------------------------------------------------------------------------
// The Arm ARM's pseudocode of each, on 32-bit values; it reads no state, so a block may call it
// anywhere (its GE and Q are the block's to write).

static int32_t s16(uint32_t x, unsigned half) { return (int16_t)(uint16_t)(x >> (16 * half)); }
static uint32_t u16(uint32_t x, unsigned half) { return (x >> (16 * half)) & 0xffffu; }
static int32_t s8(uint32_t x, unsigned i) { return (int8_t)(uint8_t)(x >> (8 * i)); }
static uint32_t u8(uint32_t x, unsigned i) { return (x >> (8 * i)) & 0xffu; }

// SignedSatQ / UnsignedSatQ of an i64 to `bits` bits: the value, and whether it saturated.
static int64_t signed_sat(int64_t x, unsigned bits, int *sat) {
    int64_t max = (INT64_C(1) << (bits - 1)) - 1, min = -(INT64_C(1) << (bits - 1));
    if (x > max) return *sat = 1, max;
    if (x < min) return *sat = 1, min;
    return x;
}
static int64_t unsigned_sat(int64_t x, unsigned bits, int *sat) {
    int64_t max = (INT64_C(1) << bits) - 1;
    if (x > max) return *sat = 1, max;
    if (x < 0) return *sat = 1, 0;
    return x;
}

static uint64_t parallel(uint32_t a, uint32_t b, unsigned family, unsigned kind) {
    int sign = family < 3;
    unsigned style = family % 3; // 0 modular (with GE), 1 saturating, 2 halving
    uint32_t res = 0, ge = 0;
    int sat = 0;
    if (kind < 4) { // halves
        for (unsigned h = 0; h < 2; ++h) {
            int64_t x = sign ? s16(a, h) : (int64_t)u16(a, h);
            // ADD16: a.h + b.h; SUB16: a.h - b.h; ASX: lo = a.lo - b.hi, hi = a.hi + b.lo; SAX:
            // lo = a.lo + b.hi, hi = a.hi - b.lo.
            unsigned bh = (kind == 1 || kind == 2) ? 1 - h : h;
            int64_t y = sign ? s16(b, bh) : (int64_t)u16(b, bh);
            int add = kind == 0 || (kind == 1 && h == 1) || (kind == 2 && h == 0);
            int64_t r = add ? x + y : x - y;
            int64_t out;
            if (style == 0) {
                out = r;
                if (sign ? r >= 0 : (add ? r >= 0x10000 : r >= 0)) ge |= 3u << (2 * h);
            } else if (style == 1) {
                out = sign ? signed_sat(r, 16, &sat) : unsigned_sat(r, 16, &sat);
            } else {
                out = (r - (r & 1)) / 2; // floor(r / 2): bits [n:1] of the exact result
            }
            res |= ((uint32_t)out & 0xffffu) << (16 * h);
        }
    } else { // bytes: kind 4 ADD8, 7 SUB8
        int add = kind == 4;
        for (unsigned i = 0; i < 4; ++i) {
            int64_t x = sign ? s8(a, i) : (int64_t)u8(a, i);
            int64_t y = sign ? s8(b, i) : (int64_t)u8(b, i);
            int64_t r = add ? x + y : x - y, out;
            if (style == 0) {
                out = r;
                if (sign ? r >= 0 : (add ? r >= 0x100 : r >= 0)) ge |= 1u << i;
            } else if (style == 1) {
                out = sign ? signed_sat(r, 8, &sat) : unsigned_sat(r, 8, &sat);
            } else {
                out = (r - (r & 1)) / 2;
            }
            res |= ((uint32_t)out & 0xffu) << (8 * i);
        }
    }
    return res | (uint64_t)ge << 32;
}

uint64_t aarch32_dsp(uint32_t a, uint32_t b, uint32_t op, uint32_t ge, uint32_t field) {
    int sat = 0;
    int64_t r;
    switch (op) {
    case A32_DSP_SEL: {
        uint32_t res = 0;
        for (unsigned i = 0; i < 4; ++i) res |= (((ge >> i) & 1u) ? u8(a, i) : u8(b, i)) << (8 * i);
        return res;
    }
    // QADD Rd, Rm, Rn is a = Rm, b = Rn; QDADD doubles b (Rn), saturating, first.
    case A32_DSP_QADD: r = signed_sat((int64_t)(int32_t)a + (int32_t)b, 32, &sat); break;
    case A32_DSP_QSUB: r = signed_sat((int64_t)(int32_t)a - (int32_t)b, 32, &sat); break;
    case A32_DSP_QDADD:
    case A32_DSP_QDSUB: {
        int64_t d = signed_sat(2 * (int64_t)(int32_t)b, 32, &sat);
        r = signed_sat(op == A32_DSP_QDADD ? (int32_t)a + d : (int32_t)a - d, 32, &sat);
        break;
    }
    case A32_DSP_SSAT: r = signed_sat((int32_t)a, field + 1, &sat); break;
    case A32_DSP_USAT: r = unsigned_sat((int32_t)a, field, &sat); break;
    case A32_DSP_SSAT16:
    case A32_DSP_USAT16: {
        uint32_t res = 0;
        for (unsigned h = 0; h < 2; ++h) {
            int64_t x = s16(a, h);
            x = op == A32_DSP_SSAT16 ? signed_sat(x, field + 1, &sat) : unsigned_sat(x, field, &sat);
            res |= ((uint32_t)x & 0xffffu) << (16 * h);
        }
        return res | (uint64_t)sat << 36;
    }
    case A32_DSP_USAD8: {
        uint32_t sum = 0;
        for (unsigned i = 0; i < 4; ++i) sum += u8(a, i) > u8(b, i) ? u8(a, i) - u8(b, i) : u8(b, i) - u8(a, i);
        return sum;
    }
    default:
        if (op < A32_DSP_SEL) return parallel(a, b, op / 8, op % 8);
        return 0;
    }
    return ((uint64_t)r & 0xffffffffu) | (uint64_t)sat << 36;
}

static uint64_t helper_dsp(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)state;
    return aarch32_dsp((uint32_t)a, (uint32_t)b, (uint32_t)c & 0xffu, (uint32_t)(c >> 8) & 0xfu,
                       (uint32_t)(c >> 16) & 0xffu);
}

static const IrHelper helper_dsp_def = {"aarch32_dsp", helper_dsp, 0, AARCH32_HELPER_DSP, 1, NULL, NULL, NULL, 0};

// ---- VFP and Advanced SIMD -------------------------------------------------------------------------
// What they compute is AArch64's (arch/aarch64/advsimd.c): an instruction is lifted as the AArch64
// words that compute it (refactor/58-aarch32.md section 3.5). Advanced SIMD differs from VFP and from
// AArch64 in one thing: it ignores FPSCR's controls but AHP and FZ16, and computes with the "standard
// FPSCR value" (ARM DDI 0487, StandardFPSCRValue: flush to zero, default NaN, round to nearest, no
// trap enabled). FPSCR's controls are FPCR's (and its status bits FPSR's), so the helper executes the
// word with FPCR set so, then puts it back.
enum { FPCR_AHP = 1u << 26, FPCR_DN = 1u << 25, FPCR_FZ = 1u << 24, FPCR_FZ16 = 1u << 19 };

static uint64_t helper_neon(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    AArch64CpuState *s = state;
    uint32_t fpcr = s->fpcr;
    s->fpcr = (fpcr & (FPCR_AHP | FPCR_FZ16)) | FPCR_DN | FPCR_FZ;
    int r = aarch64_advsimd_exec(s, (uint32_t)insn, 0);
    s->fpcr = fpcr;
    return (uint64_t)r;
}

// VFP's conversions between floating point and (fixed-point) integers of 16 and 32 bits.
static uint64_t helper_vcvt(void *state, uint64_t v, uint64_t how, uint64_t c) {
    (void)c;
    unsigned esz = (how & AARCH32_VCVT_DOUBLE) ? 8u : 4u, bits = (how & AARCH32_VCVT_INT16) ? 16u : 32u;
    unsigned fbits = (unsigned)(how >> AARCH32_VCVT_FBITS_SHIFT) & 0xffu;
    int is_unsigned = (how & AARCH32_VCVT_UNSIGNED) != 0;
    if (how & AARCH32_VCVT_TO_INT)
        return aarch64_fp_to_fixed(state, v, esz, bits, fbits, is_unsigned,
                                   (unsigned)(how >> AARCH32_VCVT_ROUNDING_SHIFT) & 7u);
    return aarch64_fixed_to_fp(state, v, bits, fbits, is_unsigned, esz, (unsigned)(how >> AARCH32_VCVT_ROUNDING_SHIFT) & 7u);
}

static const IrHelper helper_neon_def = {"aarch32_neon", helper_neon, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                         AARCH32_HELPER_NEON, 1, NULL, NULL, NULL, 0};
static const IrHelper helper_vcvt_def = {"aarch32_vcvt", helper_vcvt, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                         AARCH32_HELPER_VCVT, 1, NULL, NULL, NULL, 0};

static uint64_t helper_counter(void *state, uint64_t which, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    const AArch64CpuEnv *env = ((const AArch64CpuState *)state)->env;
    if (which) return env && env->cntfrq ? env->cntfrq : UINT64_C(1000000000);
    return env && env->cntvct ? env->cntvct(env->ctx) : 0;
}

static const IrHelper helper_counter_def = {"aarch32_counter", helper_counter, IR_HELPER_READS_STATE,
                                            AARCH32_HELPER_COUNTER, 1, NULL, NULL, NULL, 0};

_Static_assert(AARCH64_HELPER_FP_OP == 1 && AARCH64_HELPER_SIMD_OP == 2 && AARCH64_HELPER_CRC32 == 3,
               "AArch32's table keeps AArch64's helpers under their numbers");
const IrHelper *const aarch32_ir_helpers[AARCH32_HELPER_COUNT] = {
    [AARCH32_HELPER_DSP] = &helper_dsp_def,
    [AARCH64_HELPER_FP_OP] = &aarch64_helper_fp_op,
    [AARCH64_HELPER_SIMD_OP] = &aarch64_helper_simd_op,
    [AARCH64_HELPER_CRC32] = &aarch64_helper_crc32,
    [AARCH32_HELPER_NEON] = &helper_neon_def,
    [AARCH32_HELPER_VCVT] = &helper_vcvt_def,
    [AARCH32_HELPER_COUNTER] = &helper_counter_def,
};

// A call of the Advanced SIMD helper a back end may make itself: AArch64's lowering of the word
// (aarch64_simd_call), whose guard on FPCR is moot here: the standard FPSCR value rounds to nearest,
// and its FZ and DN change nothing for the operands and results the lowering's own guard lets through
// (no NaN, no subnormal), but for the maximum and minimum, which AArch64 lowers without excluding
// subnormal operands (they need FZ clear): those stay calls. VFP's words (AARCH64_HELPER_FP_OP,
// vfp.c) run under FPCR, which holds FPSCR's controls: their lowering is AArch64's as it is, guard
// and all.
static int simd_call(uint16_t id, uint64_t a, uint64_t b, uint64_t c, IrSimdCall *out) {
    if (id == AARCH64_HELPER_FP_OP) return aarch64_simd_call(id, a, b, c, out);
    if (id != AARCH32_HELPER_NEON || !aarch64_simd_call(AARCH64_HELPER_SIMD_OP, a, b, c, out)) return 0;
    if (out->op == IR_SIMD_MIN || out->op == IR_SIMD_MAX) return 0;
    if (out->op != IR_SIMD_SHA256) out->mask = 0, out->expected = 0;
    return 1;
}

const IrGuest aarch32_ir_guest = {
    .name = "aarch32",
    .state_size = sizeof(AArch64CpuState),
    .pc_offset = AARCH64_SLOT_PC,
    .slot_name = slot_name,
    .scratch_offset = AARCH64_SLOT_SCRATCH,
    .scratch_size = sizeof(((AArch64CpuState *)0)->scratch),
    .flags_offset = AARCH64_SLOT_N,
    .flags_size = 4u * sizeof(uint32_t),
    .flags_bool = 1,
    .helpers = aarch32_ir_helpers,
    .helper_count = AARCH32_HELPER_COUNT,
    .simd_call = simd_call,
    .pinned_offsets = {AARCH64_SLOT_X(13), AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(14)},
    .pinned_count = 4,
    .stack_offsets = {AARCH64_SLOT_X(13)},
    .stack_offset_count = 1,
    .syscall_number_offset = AARCH64_SLOT_X(7),
    .syscall_result_offset = AARCH64_SLOT_X(0),
    .syscall_argument_offsets = {AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(2),
                                 AARCH64_SLOT_X(3), AARCH64_SLOT_X(4), AARCH64_SLOT_X(5)},
    .syscall_argument_count = 6,
    .code_sync_offset = AARCH64_SLOT_SYNC_NLO,
};

// ---- What an exit means to the guest --------------------------------------------------------------
//
// As aarch64_cpu_exit, with what AArch32 differs in: an alignment fault (a misaligned LDRD, STRD,
// LDM, STM, or a BX to an A32 address with bit 1 set) is SIGBUS with BUS_ADRALN, as arm64 Linux
// reports a compat task's (do_alignment_fault), and the address of an instruction a signal names is
// the key's address, without its T bit and ITSTATE.
int aarch32_cpu_exit(AArch64CpuState *s, const IrExit *e) {
    enum { SIGBUS_ = 7, BUS_ADRALN_ = 1 };
    int kind = aarch64_cpu_exit(s, e);
    if ((e->kind == IR_EXIT_FAULT && e->fault == IR_FAULT_GENERAL) ||
        (e->kind == IR_EXIT_TRAP && e->trap == IR_TRAP_GENERAL)) {
        s->exit_info[0] = SIGBUS_;
        s->exit_info[1] = BUS_ADRALN_;
        s->exit_info[2] = (uint32_t)e->info;
    } else if (e->kind == IR_EXIT_TRAP && e->trap != IR_TRAP_FETCH) {
        s->exit_info[2] = aarch32_key_address(s->pc);
    }
    return kind;
}
