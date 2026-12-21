// The AArch32 guest's IR description and helpers (lift.h): AArch64CpuState under AArch32's names.

#include "lift.h"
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

static const IrHelper helper_dsp_def = {"aarch32_dsp", helper_dsp, 0, AARCH32_HELPER_DSP, 1};

const IrHelper *const aarch32_ir_helpers[AARCH32_HELPER_COUNT] = {
    [AARCH32_HELPER_DSP] = &helper_dsp_def,
};

const IrGuest aarch32_ir_guest = {
    .name = "aarch32",
    .state_size = sizeof(AArch64CpuState),
    .pc_offset = AARCH64_SLOT_PC,
    .slot_name = slot_name,
    .scratch_offset = AARCH64_SLOT_SCRATCH,
    .scratch_size = sizeof(((AArch64CpuState *)0)->scratch),
    .flags_offset = AARCH64_SLOT_N,
    .flags_size = 4u * sizeof(uint32_t),
    .helpers = aarch32_ir_helpers,
    .helper_count = AARCH32_HELPER_COUNT,
    .pinned_offsets = {AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(14), AARCH64_SLOT_X(13)},
    .pinned_count = 4,
    .stack_offsets = {AARCH64_SLOT_X(13)},
    .stack_offset_count = 1,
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

uint64_t aarch32_hwcap(void) {
    // HALF, THUMB, FAST_MULT, EDSP, TLS, IDIVA, IDIVT, LPAE: arm64's COMPAT_ELF_HWCAP_DEFAULT.
    enum { HALF = 1u << 1, THUMB = 1u << 2, FAST_MULT = 1u << 4, EDSP = 1u << 7, TLS = 1u << 15,
           IDIVA = 1u << 17, IDIVT = 1u << 18, LPAE = 1u << 20 };
    return HALF | THUMB | FAST_MULT | EDSP | TLS | IDIVA | IDIVT | LPAE;
}
