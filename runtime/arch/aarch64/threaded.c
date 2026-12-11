// The threaded tier (threaded.h; refactor/32-no-jit.md, section 4.4, milestone M1): the arrays of
// operations made from the front end's decoding (decode.h), the generic gadgets that run them, and
// the loop a thread of the tier runs in.
//
// An array is a unit's header (ThreadedUnit: the window it was made for), one operation for each
// of the unit's FN_CODE_WORDS instructions, one more that goes on at the next unit, and a pool of
// the 64-bit values operations need (an ID register's value). Every operation has the same size, so
// a branch within the unit goes to op + (target - pc) / 4 at once; a branch out of it, an indirect
// one and an ISB go through the engine's lookup (aarch64_shadow_threaded_lookup), as translated
// code's go through the table.
//
// Running an instruction as it is. Most of what a guest runs (integer and SIMD&FP data processing,
// the accesses of loads and stores, system registers) is not rewritten by the translator either:
// translated code runs the guest's own instruction. The tier runs it too, from the library of
// threaded_exec.S: the instruction of the same family (threaded_families.h) and the same fields,
// but with the library's registers, into which it loads the guest's, and out of which it stores
// those the instruction writes (aarch64_threaded_exec), NZCV, FPCR and FPSR the guest's around it.
// What the instruction computes is so the CPU's, bit for bit, as translated code's is. C does what
// the translator rewrites (branches, guest addresses, SP in a window, exclusives) and the
// instructions whose immediates are too wide for a library (move wide, bitfield, the immediates of
// ADD, SUB and the logical operations, AdvSIMD's modified immediate, conditional select and
// compare).

#include "threaded.h"
#include "decode.h"
#include "../window.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// ---- The library (threaded_exec.S) ---------------------------------------------------------------

typedef struct {
    uint64_t x[8];
    uint64_t nzcv, fpcr, fpsr, pad;
    _Alignas(16) unsigned char v[8][16];
} AArch64ThreadedFrame;
_Static_assert(offsetof(AArch64ThreadedFrame, x) == FN_TFRAME_X, "FN_TFRAME_X");
_Static_assert(offsetof(AArch64ThreadedFrame, nzcv) == FN_TFRAME_NZCV, "FN_TFRAME_NZCV");
_Static_assert(offsetof(AArch64ThreadedFrame, fpcr) == FN_TFRAME_FPCR, "FN_TFRAME_FPCR");
_Static_assert(offsetof(AArch64ThreadedFrame, fpsr) == FN_TFRAME_FPSR, "FN_TFRAME_FPSR");
_Static_assert(offsetof(AArch64ThreadedFrame, v) == FN_TFRAME_V, "FN_TFRAME_V");
_Static_assert(sizeof(AArch64ThreadedFrame) == FN_TFRAME_SIZE, "FN_TFRAME_SIZE");

extern const unsigned char aarch64_threaded_code_begin[], aarch64_threaded_code_end[];
void aarch64_threaded_exec(AArch64ThreadedFrame *frame, const void *entry, AArch64ThreadState *state);
void aarch64_threaded_exec_general(AArch64ThreadedFrame *frame, const void *entry, AArch64ThreadState *state);
void aarch64_threaded_exec_hint(uint64_t regs[4], const void *entry, AArch64ThreadState *state);
uint64_t aarch64_threaded_load_delta(uintptr_t table, uint32_t index, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas8(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas16(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas32(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas64(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
void aarch64_threaded_cas128(uintptr_t host, const uint64_t expected[2], const uint64_t desired[2], uint64_t old[2],
                             AArch64ThreadState *state);
void aarch64_threaded_load_pair64(uintptr_t host, uint64_t out[2], AArch64ThreadState *state);

#define TF(name, ...) extern const unsigned char aarch64_tf_##name[];
#include "threaded_families.h"
#undef TF
extern const unsigned char aarch64_tf_hint[];

enum {
#define TF(name, ...) FAM_##name,
#include "threaded_families.h"
#undef TF
    FAM_COUNT
};

typedef struct {
    const unsigned char *entries;
    uint32_t base;
    uint8_t kind[4]; // of the fields at bits 0, 5, 16 and 10
    uint8_t out;
    uint8_t shift[4], width[4];
} Family;

static const Family families[FAM_COUNT] = {
#define TF(name, base, k0, k5, k16, k10, out, s0, w0, s1, w1, s2, w2, s3, w3)                                    \
    {aarch64_tf_##name, (uint32_t)(base), {k0, k5, k16, k10}, out, {s0, s1, s2, s3}, {w0, w1, w2, w3}},
#include "threaded_families.h"
#undef TF
};
_Static_assert(FAM_COUNT < 256, "a family's number fits an operation's argument");

static const unsigned field_shift[4] = {0, 5, 16, 10};
static const unsigned library_x[4] = {4, 2, 6, 3}, library_v[4] = {0, 1, 5, 6};

// The member of family `f` for instruction `insn`.
static uint32_t family_index(unsigned f, uint32_t insn) {
    const Family *family = &families[f];
    uint32_t index = 0;
    unsigned at = 0;
    for (int k = 0; k < 4; ++k) {
        index |= ((insn >> family->shift[k]) & ((1u << family->width[k]) - 1)) << at;
        at += family->width[k];
    }
    return index;
}

// Whether `insn` is an instruction of family `f`: its bits but the varying fields and the register
// fields are the family's.
static int family_matches(unsigned f, uint32_t insn) {
    const Family *family = &families[f];
    uint32_t vary = 0;
    for (int k = 0; k < 4; ++k) {
        vary |= ((1u << family->width[k]) - 1) << family->shift[k];
        if (family->kind[k] == TFK_VIDX) vary |= 15u << 16;
        else if (family->kind[k] != TFK_NONE) vary |= 31u << field_shift[k];
    }
    return (insn & ~vary) == (family->base & ~vary);
}

// Whether a by-element operation's element register is 4 bits (v0..v15, M is a bit of the index)
// rather than M:Rm.
static int element_register_4bits(uint32_t insn) {
    unsigned size = (insn >> 22) & 3u, u = (insn >> 29) & 1u, opcode = (insn >> 12) & 15u;
    switch (size) {
    case 0: return (!u && (opcode == 1 || opcode == 5 || opcode == 9)) || (u && opcode == 9); // FP16
    case 1: return u || opcode != 15;                                                       // not BFDOT
    case 2: return (!u && (opcode == 0 || opcode == 4)) || (u && (opcode == 8 || opcode == 12)); // FMLAL
    default: return !u && opcode == 15;                                                     // BFMLAL
    }
}

// The registers a structure load or store names.
static unsigned struct_registers(uint32_t insn) {
    if (!(insn & 1u << 24)) {
        static const unsigned char registers[16] = {4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2};
        return registers[(insn >> 12) & 15u];
    }
    return (((insn >> 13) & 1u) << 1 | ((insn >> 21) & 1u)) + 1;
}

// ---- Units and operations -------------------------------------------------------------------------

// The header of a unit's array, the size of an operation, before the operations.
typedef struct {
    uint8_t window;   // AARCH64_WINDOW_*
    uint8_t shift;    // a chunked window's chunk bits
    uint8_t redirect; // the low window of fixed programs (no window)
    uint8_t pad[5];
    uint64_t fixed_bias; // its bias
} ThreadedUnit;
_Static_assert(sizeof(ThreadedUnit) == sizeof(AArch64ThreadedOp), "the header is an operation's size");

enum { UNIT_OPS = FN_CODE_WORDS + 1, POOL_MAX = FN_CODE_WORDS };

static inline const ThreadedUnit *unit_of(const AArch64ThreadedOp *op, uint64_t pc) {
    return (const ThreadedUnit *)(op - ((pc & (FN_CODE_SIZE - 1)) >> 2)) - 1;
}

static inline const uint64_t *pool_of(const ThreadedUnit *unit) {
    return (const uint64_t *)((const AArch64ThreadedOp *)(unit + 1) + UNIT_OPS);
}

#if defined(__has_attribute)
#if __has_attribute(musttail)
#define TAIL __attribute__((musttail)) return
#endif
#endif
#ifndef TAIL
#define TAIL return
#endif

typedef AArch64ThreadState State;
typedef AArch64ThreadedOp Op;
#define GADGET(name) static uintptr_t name(State *s, const Op *op, uint64_t pc)

// On to the next operation.
#define NEXT()                                                                                               \
    do {                                                                                                     \
        const Op *next_ = op + 1;                                                                            \
        TAIL next_->gadget(s, next_, pc + 4);                                                                \
    } while (0)

// On at guest pc `to`: at once within the unit, else through the engine.
#define GO(to)                                                                                               \
    do {                                                                                                     \
        uint64_t to_ = (to);                                                                                 \
        if (!((to_ ^ pc) & ~(uint64_t)(FN_CODE_SIZE - 4))) {                                                 \
            const Op *at_ = op + ((int64_t)(to_ - pc) >> 2);                                                 \
            TAIL at_->gadget(s, at_, to_);                                                                   \
        }                                                                                                    \
        s->threaded.pc = to_;                                                                                \
        return 0;                                                                                            \
    } while (0)

static inline uint64_t reg(const State *s, unsigned r) { return s->threaded.x[r]; } // x[31] is 0
static inline void set_reg(State *s, unsigned r, uint64_t value) {
    if (r != 31) s->threaded.x[r] = value;
}
static inline void set_reg_sf(State *s, unsigned r, uint64_t value, int sf) { set_reg(s, r, sf ? value : (uint32_t)value); }

// The thread leaves the tier and calls out; `next` is where the engine sends it on.
static uintptr_t come_back(State *s, uintptr_t next) {
    if (next != (uintptr_t)aarch64_threaded_entry) return next; // translated code: saved_x holds the registers
    aarch64_threaded_load(s);
    return 0;
}

// ---- Conditions and flags -------------------------------------------------------------------------

static int condition_holds(uint64_t nzcv, unsigned cond) {
    int n = (int)(nzcv >> 31 & 1), z = (int)(nzcv >> 30 & 1), c = (int)(nzcv >> 29 & 1), v = (int)(nzcv >> 28 & 1);
    int holds;
    switch (cond >> 1) {
    case 0: holds = z; break;
    case 1: holds = c; break;
    case 2: holds = n; break;
    case 3: holds = v; break;
    case 4: holds = c && !z; break;
    case 5: holds = n == v; break;
    case 6: holds = n == v && !z; break;
    default: return 1; // AL and NV
    }
    return (cond & 1) ? !holds : holds;
}

// AddWithCarry of the architecture, 64 or 32 bits: the result and NZCV.
static uint64_t add_with_carry(uint64_t a, uint64_t b, unsigned carry, int sf, uint64_t *nzcv) {
    uint64_t n, z, c, v, result;
    if (sf) {
        unsigned __int128 sum = (unsigned __int128)a + b + carry;
        result = (uint64_t)sum;
        n = result >> 63;
        c = (uint64_t)(sum >> 64);
        v = ((a ^ result) & (b ^ result)) >> 63;
    } else {
        uint64_t sum = (uint64_t)(uint32_t)a + (uint32_t)b + carry;
        result = (uint32_t)sum;
        n = result >> 31;
        c = sum >> 32;
        v = (((uint32_t)a ^ result) & ((uint32_t)b ^ result)) >> 31;
    }
    z = result == 0;
    *nzcv = n << 31 | z << 30 | c << 29 | v << 28;
    return result;
}

// ---- Guest memory (shadow_emit.c, "Guest windows") ------------------------------------------------

// Runs member `index` of family `f` on `frame`, with the guest's NZCV, FPCR and FPSR.
// Whether family `f` reads and writes no SIMD&FP register, FPCR or FPSR.
static int family_general(unsigned f) {
    return f <= FAM_extr || ((f >= FAM_m1g && f <= FAM_mzva) && f != FAM_m1v && f != FAM_mpv && f != FAM_mmult &&
                             f != FAM_msingle);
}

static __attribute__((noinline)) void run_member(State *s, unsigned f, uint32_t index, AArch64ThreadedFrame *frame) {
    AArch64ThreadedRegs *t = &s->threaded;
    if (family_general(f)) {
        frame->nzcv = t->nzcv;
        aarch64_threaded_exec_general(frame, families[f].entries + (size_t)index * 8, s);
        t->nzcv = frame->nzcv;
        return;
    }
    frame->nzcv = t->nzcv;
    frame->fpcr = t->fpcr;
    frame->fpsr = t->fpsr;
    aarch64_threaded_exec(frame, families[f].entries + (size_t)index * 8, s);
    t->nzcv = frame->nzcv;
    t->fpcr = frame->fpcr;
    t->fpsr = frame->fpsr;
}

// Use the same guarded table as the JIT. The load is in the fault-aware library, but needs no
// guest register frame: the table lookup does not use or change the guest's flags or registers.
static uint64_t chunk_delta(State *s, const ThreadedUnit *unit, uint64_t address) {
    uint32_t index = (uint32_t)(aarch64_untag_address(address) >> unit->shift);
    return aarch64_threaded_load_delta(s->fixed_bias, index, s);
}

// The host address of guest address `ea` that the instruction accesses; `low` is what the low
// window of fixed programs decides by (the base register's value, as translated code's LSR #32).
static uintptr_t host_of(State *s, const ThreadedUnit *unit, uint64_t low, uint64_t ea) {
    switch (unit->window) {
    case AARCH64_WINDOW_NONE: return unit->redirect && !(low >> 32) ? (uintptr_t)(ea + s->fixed_bias) : (uintptr_t)ea;
    case AARCH64_WINDOW_LINEAR: return (uintptr_t)(s->fixed_bias + ea);
    case AARCH64_WINDOW_LINEAR_4G: return (uintptr_t)(s->fixed_bias + (uint32_t)ea);
    default: return (uintptr_t)(ea + chunk_delta(s, unit, ea));
    }
}

// SP's value as the guest reads it, and SP set from a value (shadow_emit.c, emit_window_sp).
static uint64_t guest_sp(const State *s) {
    return aarch64_window_guest_sp(s->window, s->threaded.sp);
}
static void set_sp_from_value(State *s, const ThreadedUnit *unit, uint64_t value) {
    if (unit->window == AARCH64_WINDOW_CHUNKED)
        value += chunk_delta(s, unit, value);
    else if (unit->window)
        value += s->fixed_bias;
    s->threaded.sp = value;
}

// ---- Running a member of the library ------------------------------------------------------------

// Instruction `insn`, as member `index` of family `f`, with `host` the host address of a load or
// store: its registers from the guest's, the member, what it writes back.
static __attribute__((noinline)) void exec_member(State *s, unsigned f, uint32_t index, uint32_t insn, uintptr_t host) {
    const Family *family = &families[f];
    AArch64ThreadedRegs *t = &s->threaded;
    AArch64ThreadedFrame frame;
    unsigned count = 0;
    for (int k = 0; k < 4; ++k) {
        unsigned r = (insn >> field_shift[k]) & 31u;
        switch (family->kind[k]) {
        case TFK_X: frame.x[library_x[k]] = t->x[r]; break;
        case TFK_XPAIR:
            frame.x[library_x[k]] = t->x[r];
            frame.x[library_x[k] + 1] = t->x[r == 31 ? 31 : r + 1];
            break;
        case TFK_V: memcpy(frame.v[library_v[k]], t->v[r], 16); break;
        case TFK_VIDX: memcpy(frame.v[5], t->v[element_register_4bits(insn) ? r & 15u : r], 16); break;
        case TFK_VTBL:
            for (unsigned i = 0; i <= ((insn >> 13) & 3u); ++i) memcpy(frame.v[1 + i], t->v[(r + i) & 31u], 16);
            break;
        case TFK_VLIST:
            count = struct_registers(insn);
            for (unsigned i = 0; i < count; ++i) memcpy(frame.v[i], t->v[(r + i) & 31u], 16);
            break;
        case TFK_ADDR: frame.x[2] = host; break;
        default: break;
        }
    }
    run_member(s, f, index, &frame);
    for (int k = 0; k < 4; ++k) {
        static const uint8_t out_of[4] = {TFO_0, 0, TFO_16, TFO_10};
        if (!(family->out & out_of[k])) continue;
        unsigned r = (insn >> field_shift[k]) & 31u;
        switch (family->kind[k]) {
        case TFK_X: set_reg(s, r, frame.x[library_x[k]]); break;
        case TFK_XPAIR:
            set_reg(s, r, frame.x[library_x[k]]);
            if (r != 31) set_reg(s, r + 1, frame.x[library_x[k] + 1]);
            break;
        case TFK_V: memcpy(t->v[r], frame.v[library_v[k]], 16); break;
        case TFK_VLIST:
            for (unsigned i = 0; i < count; ++i) memcpy(t->v[(r + i) & 31u], frame.v[i], 16);
            break;
        default: break;
        }
    }
}

// An operation that runs its instruction as a member of the library (arg: index << 8 | family).
GADGET(g_exec) {
    s->threaded.pc = pc; // it may fault (an instruction the host CPU refuses)
    exec_member(s, op->arg & 255u, op->arg >> 8, op->insn, 0);
    NEXT();
}

static __attribute__((noinline)) void run_hint(State *s, uint32_t insn) {
    AArch64ThreadedRegs *t = &s->threaded;
    uint64_t regs[4] = {t->x[16], t->x[17], t->x[30], t->sp};
    aarch64_threaded_exec_hint(regs, aarch64_tf_hint + ((insn >> 5) & 127u) * 8, s);
    t->x[16] = regs[0], t->x[17] = regs[1], t->x[30] = regs[2];
}

GADGET(g_hint) {
    s->threaded.pc = pc;
    run_hint(s, op->insn);
    NEXT();
}

// ---- Control flow, system calls, traps ----------------------------------------------------------

GADGET(g_nop) { NEXT(); }

// The unit's last operation: on at the next unit.
GADGET(g_end) {
    (void)op;
    s->threaded.pc = pc;
    return 0;
}

static __attribute__((noinline)) uintptr_t trap_out(State *s, uint64_t pc, unsigned kind) {
    s->threaded.pc = pc;
    aarch64_threaded_save(s);
    return come_back(s, aarch64_shadow_handle_trap(s, pc, kind));
}

// A trap (arg: FN_TRAP_*): SIGILL for an instruction the guest's CPU lacks, BRK, an SVC other than
// Linux's, an instruction the tier cannot run.
GADGET(g_trap) { return trap_out(s, pc, op->arg); }

static __attribute__((noinline)) uintptr_t syscall_out(State *s, uint64_t pc) {
    s->threaded.pc = pc + 4;
    aarch64_threaded_save(s);
    return come_back(s, aarch64_shadow_handle_syscall(s, pc + 4));
}

GADGET(g_svc) {
    (void)op;
    return syscall_out(s, pc);
}

GADGET(g_b) { GO(pc + (uint64_t)(aarch64_sign_extend(op->insn & 0x03ffffffu, 26) * 4)); }

GADGET(g_bl) {
    s->threaded.x[30] = pc + 4;
    GO(pc + (uint64_t)(aarch64_sign_extend(op->insn & 0x03ffffffu, 26) * 4));
}

GADGET(g_bcond) {
    if (condition_holds(s->threaded.nzcv, op->insn & 15u))
        GO(pc + (uint64_t)(aarch64_sign_extend((op->insn >> 5) & 0x7ffffu, 19) * 4));
    NEXT();
}

GADGET(g_cbz) {
    uint32_t insn = op->insn;
    uint64_t value = reg(s, insn & 31u);
    if (!(insn >> 31)) value = (uint32_t)value;
    if ((value != 0) == ((insn >> 24) & 1u)) GO(pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x7ffffu, 19) * 4));
    NEXT();
}

GADGET(g_tbz) {
    uint32_t insn = op->insn;
    unsigned bit = (insn >> 31) << 5 | ((insn >> 19) & 31u);
    if (((reg(s, insn & 31u) >> bit) & 1u) == ((insn >> 24) & 1u))
        GO(pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x3fffu, 14) * 4));
    NEXT();
}

// BR, BLR, RET (arg: 1 for BLR).
GADGET(g_branch_register) {
    uint64_t target = reg(s, (op->insn >> 5) & 31u);
    if (op->arg) s->threaded.x[30] = pc + 4;
    GO(target);
}

GADGET(g_adr) {
    uint32_t insn = op->insn;
    uint32_t imm = (((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3u);
    int64_t off = aarch64_sign_extend(imm, 21);
    uint64_t address = (insn & 0x80000000u) ? ((pc & ~(uint64_t)4095u) + (uint64_t)(off * 4096)) : (pc + (uint64_t)off);
    set_reg(s, insn & 31u, address);
    NEXT();
}

// MRS of CTR_EL0 or an ID register: the value in the unit's pool (arg: its index).
GADGET(g_read_value) {
    set_reg(s, op->insn & 31u, pool_of(unit_of(op, pc))[op->arg]);
    NEXT();
}

GADGET(g_read_tls) {
    set_reg(s, op->insn & 31u, s->tls);
    NEXT();
}

GADGET(g_write_tls) {
    s->tls = reg(s, op->insn & 31u);
    NEXT();
}

// IC IVAU (shadow_emit.c, "Cache maintenance"): the code named grows by the line.
GADGET(g_ic_ivau) {
    uint64_t line = reg(s, op->insn & 31u) & ~(uint64_t)(FN_ICACHE_LINE - 1);
    uint64_t hi = s->sync_hi, end = line + FN_ICACHE_LINE;
    if ((int64_t)(hi - end) < 0) hi = end;
    s->sync_hi = hi;
    uint64_t flo = s->sync_flo, low = FN_SYNC_EMPTY - line;
    if ((int64_t)(flo - low) < 0) flo = low;
    s->sync_flo = flo;
    NEXT();
}

// DSB (arg 0) and ISB (1): to the engine first when the thread named code; after an ISB the next
// instruction is looked up again, as translated code does.
GADGET(g_barrier) {
    if (s->sync_hi) return trap_out(s, pc, FN_TRAP_SYNC);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (op->arg) {
        s->threaded.pc = pc + 4;
        return 0;
    }
    NEXT();
}

GADGET(g_dmb) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    NEXT();
}

GADGET(g_clrex) {
    s->threaded.monitor = 0;
    NEXT();
}

static __attribute__((noinline)) void dc_zva(State *s, uintptr_t host) {
    AArch64ThreadedFrame frame;
    frame.x[2] = host;
    run_member(s, FAM_mzva, 0, &frame);
}

GADGET(g_dc_zva) {
    s->threaded.pc = pc;
    uint64_t value = reg(s, op->insn & 31u);
    dc_zva(s, host_of(s, unit_of(op, pc), value, value));
    NEXT();
}

// ---- Data processing in C ----------------------------------------------------------------------

static uint64_t ones(unsigned count) { return count >= 64 ? UINT64_MAX : (UINT64_C(1) << count) - 1; }

static uint64_t rotate_right(uint64_t value, unsigned amount, unsigned width) {
    amount %= width;
    value &= ones(width);
    if (!amount) return value;
    return ((value >> amount) | (value << (width - amount))) & ones(width);
}

static uint64_t replicate(uint64_t element, unsigned esize, unsigned width) {
    uint64_t result = 0;
    for (unsigned at = 0; at < width; at += esize) result |= (element & ones(esize)) << at;
    return result;
}

// DecodeBitMasks of the architecture; -1 for an encoding that does not exist.
static int decode_bit_masks(unsigned n, unsigned imms, unsigned immr, int immediate, unsigned width, uint64_t *wmask,
                            uint64_t *tmask) {
    unsigned combined = n << 6 | (~imms & 63u);
    if (!combined) return -1;
    unsigned len = 31u - (unsigned)__builtin_clz(combined);
    if (len < 1) return -1;
    unsigned levels = (1u << len) - 1, esize = 1u << len;
    if (esize > width || (immediate && (imms & levels) == levels)) return -1;
    unsigned s_ = imms & levels, r = immr & levels, d = (s_ - r) & levels;
    *wmask = replicate(rotate_right(ones(s_ + 1), r, esize), esize, width);
    *tmask = replicate(ones(d + 1), esize, width);
    return 0;
}

// MOVN, MOVZ, MOVK.
GADGET(g_move_wide) {
    uint32_t insn = op->insn;
    int sf = (int)(insn >> 31);
    unsigned opc = (insn >> 29) & 3u, shift = ((insn >> 21) & 3u) * 16;
    uint64_t imm = (uint64_t)((insn >> 5) & 0xffffu) << shift, value;
    if (opc == 0) value = ~imm;
    else if (opc == 2) value = imm;
    else value = (reg(s, insn & 31u) & ~(UINT64_C(0xffff) << shift)) | imm;
    set_reg_sf(s, insn & 31u, value, sf);
    NEXT();
}

// SBFM, BFM, UBFM.
GADGET(g_bitfield) {
    uint32_t insn = op->insn;
    int sf = (int)(insn >> 31);
    unsigned opc = (insn >> 29) & 3u, width = sf ? 64 : 32;
    unsigned immr = (insn >> 16) & 63u, imms = (insn >> 10) & 63u;
    uint64_t wmask, tmask;
    decode_bit_masks((insn >> 22) & 1u, imms, immr, 0, width, &wmask, &tmask); // checked as it was made
    uint64_t src = reg(s, (insn >> 5) & 31u), dst = opc == 1 ? reg(s, insn & 31u) : 0;
    uint64_t bot = (dst & ~wmask) | (rotate_right(src, immr, width) & wmask);
    uint64_t top = opc == 0 ? ((src >> imms) & 1u ? ones(width) : 0) : dst;
    set_reg_sf(s, insn & 31u, ((top & ~tmask) | (bot & tmask)) & ones(width), sf);
    NEXT();
}

// CSEL, CSINC, CSINV, CSNEG.
GADGET(g_csel) {
    uint32_t insn = op->insn;
    int sf = (int)(insn >> 31);
    uint64_t value;
    if (condition_holds(s->threaded.nzcv, (insn >> 12) & 15u)) {
        value = reg(s, (insn >> 5) & 31u);
    } else {
        value = reg(s, (insn >> 16) & 31u);
        unsigned inverted = (insn >> 30) & 1u, incremented = (insn >> 10) & 1u;
        if (inverted) value = ~value;
        if (incremented) value += 1;
    }
    set_reg_sf(s, insn & 31u, value, sf);
    NEXT();
}

// CCMN, CCMP (register and immediate).
GADGET(g_ccmp) {
    uint32_t insn = op->insn;
    if (condition_holds(s->threaded.nzcv, (insn >> 12) & 15u)) {
        int sf = (int)(insn >> 31), subtract = (int)((insn >> 30) & 1u);
        uint64_t b = (insn >> 11) & 1u ? (insn >> 16) & 31u : reg(s, (insn >> 16) & 31u);
        uint64_t nzcv;
        add_with_carry(reg(s, (insn >> 5) & 31u), subtract ? ~b : b, (unsigned)subtract, sf, &nzcv);
        s->threaded.nzcv = nzcv;
    } else {
        s->threaded.nzcv = (uint64_t)(insn & 15u) << 28;
    }
    NEXT();
}

// FCCMP, FCCMPE: FCMP or FCMPE (the library's) when the condition holds.
GADGET(g_fccmp) {
    uint32_t insn = op->insn;
    if (condition_holds(s->threaded.nzcv, (insn >> 12) & 15u)) {
        s->threaded.pc = pc;
        unsigned ptype = (insn >> 22) & 3u, signaling = (insn >> 4) & 1u;
        exec_member(s, FAM_fp_cmp, ptype | signaling << 4, insn & 0xffff03e0u, 0);
    } else {
        s->threaded.nzcv = (uint64_t)(insn & 15u) << 28;
    }
    NEXT();
}

// VFPExpandImm of the architecture: an FMOV's 8-bit immediate as a float of `bits`.
static uint64_t vfp_expand(unsigned imm8, unsigned bits) {
    unsigned exponent_bits = bits == 16 ? 5 : bits == 32 ? 8 : 11, fraction_bits = bits - exponent_bits - 1;
    uint64_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1u;
    uint64_t exponent = (!b6) << (exponent_bits - 1) | (b6 ? ones(exponent_bits - 3) : 0) << 2 | ((imm8 >> 4) & 3u);
    uint64_t fraction = (uint64_t)(imm8 & 15u) << (fraction_bits - 4);
    return sign << (bits - 1) | exponent << fraction_bits | fraction;
}

// MOVI, MVNI, ORR, BIC (vector, immediate) and FMOV (vector, immediate).
GADGET(g_simd_immediate) {
    uint32_t insn = op->insn;
    unsigned q = (insn >> 30) & 1u, opbit = (insn >> 29) & 1u, cmode = (insn >> 12) & 15u, o2 = (insn >> 11) & 1u;
    unsigned imm8 = ((insn >> 16) & 7u) << 5 | ((insn >> 5) & 31u);
    uint64_t imm = 0, b = imm8;
    enum { MOVE, NOT, OR, AND_NOT } kind = MOVE;
    switch (cmode >> 1) {
    case 0: imm = replicate(b, 32, 64); break;
    case 1: imm = replicate(b << 8, 32, 64); break;
    case 2: imm = replicate(b << 16, 32, 64); break;
    case 3: imm = replicate(b << 24, 32, 64); break;
    case 4: imm = replicate(b, 16, 64); break;
    case 5: imm = replicate(b << 8, 16, 64); break;
    case 6: imm = replicate(cmode & 1u ? (b << 16 | 0xffff) : (b << 8 | 0xff), 32, 64); break;
    default:
        if (!(cmode & 1u) && !opbit) {
            imm = replicate(b, 8, 64);
        } else if (!(cmode & 1u)) {
            for (unsigned i = 0; i < 8; ++i) imm |= ((b >> i) & 1u ? UINT64_C(0xff) : 0) << (8 * i);
        } else if (o2) {
            imm = replicate(vfp_expand(imm8, 16), 16, 64);
        } else if (!opbit) {
            imm = replicate(vfp_expand(imm8, 32), 32, 64);
        } else {
            imm = vfp_expand(imm8, 64);
        }
        break;
    }
    if (cmode < 12 && (cmode & 1u)) kind = opbit ? AND_NOT : OR; // ORR, BIC: 0xx1 and 10x1
    else if (opbit && cmode < 14) kind = NOT;                     // MVNI
    uint64_t lanes[2];
    unsigned char *vd = s->threaded.v[insn & 31u];
    memcpy(lanes, vd, 16);
    for (int i = 0; i < 2; ++i) {
        switch (kind) {
        case MOVE: lanes[i] = imm; break;
        case NOT: lanes[i] = ~imm; break;
        case OR: lanes[i] |= imm; break;
        case AND_NOT: lanes[i] &= ~imm; break;
        }
    }
    if (!q) lanes[1] = 0;
    memcpy(vd, lanes, 16);
    NEXT();
}

// ---- ADD, SUB, the logical immediates, with SP (shadow_emit.c, emit_window_sp) ----------------------
//
// Translated code keeps SP the host address of the guest's stack in a window: arithmetic on SP
// itself stays on it, SP read as a value is the guest's address, SP set from a value is made the
// host's. The tier keeps threaded.sp as translated code keeps SP, and does the same.

// The value of Rn of an operation that reads SP for register 31 and that `sets` SP from its result.
static uint64_t sp_operand(const State *s, unsigned rn, int sets) {
    if (rn != 31) return reg(s, rn);
    return sets ? s->threaded.sp : guest_sp(s);
}

static void sp_result(State *s, const ThreadedUnit *unit, unsigned rn, uint64_t value) {
    if (rn == 31) s->threaded.sp = value; // SP read and set: the host's address as it is
    else set_sp_from_value(s, unit, value);
}

GADGET(g_add_immediate) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, rn = (insn >> 5) & 31u;
    int sf = (int)(insn >> 31), subtract = (int)((insn >> 30) & 1u), flags = (int)((insn >> 29) & 1u);
    uint64_t imm = (uint64_t)((insn >> 10) & 0xfffu) << ((insn >> 22) & 1u ? 12 : 0), nzcv;
    int sets = rd == 31 && !flags;
    s->threaded.pc = pc;
    uint64_t value = add_with_carry(sp_operand(s, rn, sets), subtract ? ~imm : imm, (unsigned)subtract, sf, &nzcv);
    if (flags) s->threaded.nzcv = nzcv;
    if (sets) sp_result(s, unit_of(op, pc), rn, value);
    else set_reg(s, rd, value);
    NEXT();
}

GADGET(g_logical_immediate) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, opc = (insn >> 29) & 3u;
    int sf = (int)(insn >> 31);
    uint64_t imm, tmask, a = reg(s, (insn >> 5) & 31u), value;
    decode_bit_masks((insn >> 22) & 1u, (insn >> 10) & 63u, (insn >> 16) & 63u, 1, sf ? 64 : 32, &imm, &tmask);
    switch (opc) {
    case 1: value = a | imm; break;
    case 2: value = a ^ imm; break;
    default: value = a & imm; break;
    }
    if (!sf) value = (uint32_t)value;
    if (opc == 3) {
        s->threaded.nzcv = (value >> (sf ? 63 : 31)) << 31 | (uint64_t)(value == 0) << 30;
        set_reg(s, rd, value);
    } else if (rd == 31) {
        s->threaded.pc = pc;
        set_sp_from_value(s, unit_of(op, pc), value);
    } else {
        set_reg(s, rd, value);
    }
    NEXT();
}

// ADD, SUB (extended register): the library's, with SP's value for register 31 of Rn, and SP set
// for register 31 of Rd when the flags are not.
static __attribute__((noinline)) void add_extended(State *s, const Op *op, uint64_t pc) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, rn = (insn >> 5) & 31u;
    int sets = rd == 31 && !((insn >> 29) & 1u);
    AArch64ThreadedFrame frame;
    frame.x[2] = sp_operand(s, rn, sets);
    frame.x[6] = reg(s, (insn >> 16) & 31u);
    run_member(s, FAM_addext, op->arg >> 8, &frame);
    if (sets) sp_result(s, unit_of(op, pc), rn, frame.x[4]);
    else set_reg(s, rd, frame.x[4]);
}

GADGET(g_add_extended) {
    s->threaded.pc = pc;
    add_extended(s, op, pc);
    NEXT();
}

// ---- Loads and stores -----------------------------------------------------------------------------
//
// An operation's argument: the library's family (bits 7:0), the addressing form (WindowForm, bits
// 10:8) and the family's member (from bit 11). The access is the member: the guest's instruction
// without its offset and writeback, at the host address; the writeback comes after it.

#define MEM_ARG(family, form, index) ((uint32_t)(family) | (uint32_t)(form) << 8 | (uint32_t)(index) << 11)

typedef struct {
    uintptr_t host;
    int writeback;
    uint64_t written; // the base register's value after a writeback
} Access;

static uint64_t extend_register(uint64_t value, unsigned option) {
    switch (option) {
    case 0: return (uint8_t)value;
    case 1: return (uint16_t)value;
    case 2: return (uint32_t)value;
    case 4: return (uint64_t)(int64_t)(int8_t)value;
    case 5: return (uint64_t)(int64_t)(int16_t)value;
    case 6: return (uint64_t)(int64_t)(int32_t)value;
    default: return value;
    }
}

// Where the access of `insn`, of addressing form `form`, goes. An access based on SP in a window is
// at SP's host address as it is, as translated code's; so is an emulated LSE atomic's (`lse`), which
// translated code does not redirect to the low window either.
// The memory members use a general register for the host address, so the CPU will not check
// the guest's SP for us. A window preserves SP's low bits.
static inline int misaligned_sp(const State *s, uint32_t insn) {
    return ((insn >> 5) & 31u) == 31 && (s->threaded.sp & 15u);
}

static void access_of(State *s, const ThreadedUnit *unit, uint32_t insn, WindowForm form, int lse, Access *a) {
    unsigned rn = (insn >> 5) & 31u, size = insn >> 30, vec = (insn >> 26) & 1u, opc = (insn >> 22) & 3u;
    unsigned scale = vec && (opc & 2u) ? 4u : size;
    uint64_t base = rn == 31 ? s->threaded.sp : reg(s, rn), low = base;
    int64_t disp = 0;
    a->writeback = 0;
    switch (form) {
    case WINDOW_UNSIGNED: disp = (int64_t)((insn >> 10) & 0xfffu) << scale; break;
    case WINDOW_IMM9: {
        int64_t imm = aarch64_sign_extend((insn >> 12) & 0x1ffu, 9);
        unsigned mode = (insn >> 10) & 3u;
        if (mode != 1) disp = imm;
        if (mode == 1 || mode == 3) a->writeback = 1, a->written = base + (uint64_t)imm;
        break;
    }
    case WINDOW_REGISTER: {
        unsigned shift = (insn >> 12) & 1u ? scale : 0;
        disp = (int64_t)(extend_register(reg(s, (insn >> 16) & 31u), (insn >> 13) & 7u) << shift);
        low = base + (uint64_t)disp;
        break;
    }
    case WINDOW_PAIR: {
        unsigned mode = (insn >> 23) & 3u, pair_scale = vec ? 2 + size : 2 + (size >> 1);
        int64_t imm = aarch64_sign_extend((insn >> 15) & 0x7fu, 7) * (INT64_C(1) << pair_scale);
        if (mode != 1) disp = imm;
        if (mode == 1 || mode == 3) a->writeback = 1, a->written = base + (uint64_t)imm;
        break;
    }
    case WINDOW_RCPC: disp = aarch64_sign_extend((insn >> 12) & 0x1ffu, 9); break;
    case WINDOW_STRUCT:
        if (insn & 1u << 23) {
            unsigned rm = (insn >> 16) & 31u;
            a->writeback = 1;
            a->written = base + (rm == 31 ? aarch64_struct_bytes(insn) : reg(s, rm));
        }
        break;
    case WINDOW_PLAIN: break;
    }
    uint64_t ea = base + (uint64_t)disp;
    if (rn == 31 && (unit->window || lse)) a->host = (uintptr_t)ea;
    else a->host = host_of(s, unit, low, ea);
}

static void write_back(State *s, uint32_t insn, const Access *a) {
    if (!a->writeback) return;
    unsigned rn = (insn >> 5) & 31u;
    if (rn == 31) s->threaded.sp = a->written;
    else s->threaded.x[rn] = a->written;
}

static __attribute__((noinline)) void load_store(State *s, const Op *op, uint64_t pc) {
    Access a;
    access_of(s, unit_of(op, pc), op->insn, (WindowForm)((op->arg >> 8) & 7u), 0, &a);
    exec_member(s, op->arg & 255u, op->arg >> 11, op->insn, a.host);
    write_back(s, op->insn, &a);
}

GADGET(g_load_store) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    load_store(s, op, pc);
    NEXT();
}

// LDR literal (arg: the member of m1g or m1v that loads it, as MEM_ARG).
static __attribute__((noinline)) void load_literal(State *s, const Op *op, uint64_t pc) {
    uint64_t ea = pc + (uint64_t)(aarch64_sign_extend((op->insn >> 5) & 0x7ffffu, 19) * 4);
    exec_member(s, op->arg & 255u, op->arg >> 11, op->insn, host_of(s, unit_of(op, pc), ea, ea));
}

GADGET(g_literal) {
    s->threaded.pc = pc;
    load_literal(s, op, pc);
    NEXT();
}

// A compare-and-swap of `size` (log2 of its bytes, at most 3): the old value.
static uint64_t cas(State *s, unsigned size, uintptr_t host, uint64_t expected, uint64_t desired) {
    switch (size) {
    case 0: return aarch64_threaded_cas8(host, expected, desired, s);
    case 1: return aarch64_threaded_cas16(host, expected, desired, s);
    case 2: return aarch64_threaded_cas32(host, expected, desired, s);
    default: return aarch64_threaded_cas64(host, expected, desired, s);
    }
}

// A load-acquire of `size` at `host`, through the library's LDAR.
static uint64_t load_acquire(State *s, unsigned size, uintptr_t host) {
    AArch64ThreadedFrame frame;
    frame.x[2] = host;
    run_member(s, FAM_macq, size | 1u << 2 | 1u << 3, &frame);
    return frame.x[4];
}

// LDXR, LDAXR, STXR, STLXR and their pairs (refactor/32-no-jit.md, section 4.4.5; decision 3): the
// load-exclusive reads and opens the thread's monitor at its host address; the store-exclusive is a
// compare-and-swap with what was read, and fails, without an access, where the monitor is not
// open at its address for its size. The ABA difference is accepted.
static __attribute__((noinline)) void exclusive(State *s, const Op *op, uint64_t pc) {
    uint32_t insn = op->insn;
    unsigned size = insn >> 30, rt = insn & 31u, rt2 = (insn >> 10) & 31u, rs = (insn >> 16) & 31u;
    int load = (int)((insn >> 22) & 1u), pair = (int)((insn >> 21) & 1u);
    AArch64ThreadedRegs *t = &s->threaded;
    Access a;
    access_of(s, unit_of(op, pc), insn, WINDOW_PLAIN, 0, &a);
    unsigned bytes = pair ? (size == 3 ? 16u : 8u) : 1u << size;
    if (load) {
        uint64_t value[2] = {0, 0};
        if (bytes == 16) aarch64_threaded_load_pair64(a.host, value, s);
        else value[0] = load_acquire(s, pair ? 3 : size, a.host);
        if (pair && bytes == 8) {
            set_reg(s, rt, (uint32_t)value[0]);
            set_reg(s, rt2, value[0] >> 32);
        } else {
            set_reg(s, rt, value[0]);
            if (pair) set_reg(s, rt2, value[1]);
        }
        t->monitor = a.host;
        t->monitor_size = bytes;
        t->monitor_value[0] = value[0], t->monitor_value[1] = value[1];
        return;
    }
    uint64_t failed = 1;
    if (t->monitor == a.host && t->monitor_size == bytes) {
        if (bytes == 16) {
            uint64_t desired[2] = {reg(s, rt), reg(s, rt2)}, old[2];
            aarch64_threaded_cas128(a.host, t->monitor_value, desired, old, s);
            failed = old[0] != t->monitor_value[0] || old[1] != t->monitor_value[1];
        } else {
            uint64_t desired = pair ? ((uint64_t)(uint32_t)reg(s, rt) | reg(s, rt2) << 32) : reg(s, rt);
            unsigned cas_size = pair ? 3 : size;
            failed = cas(s, cas_size, a.host, t->monitor_value[0], desired & ones(8u << cas_size)) != t->monitor_value[0];
        }
    }
    t->monitor = 0;
    set_reg(s, rs, failed);
}

GADGET(g_exclusive) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    exclusive(s, op, pc);
    NEXT();
}

// The LSE atomics on a host without them (insn_isa.h, emulate), and a CASP of the translator's own
// registers: a compare-and-swap loop.
static __attribute__((noinline)) void lse_emulate(State *s, const Op *op, uint64_t pc) {
    uint32_t insn = op->insn;
    unsigned rt = insn & 31u, rs = (insn >> 16) & 31u, size = insn >> 30;
    int is_cas = (insn & 0x3f000000u) == 0x08000000u, pair = is_cas && !(insn & 0x00800000u);
    Access a;
    access_of(s, unit_of(op, pc), insn, WINDOW_PLAIN, 1, &a);
    if (pair && !(size & 1u)) { // CASP of 32-bit registers: one 64-bit compare-and-swap
        uint64_t expected = (uint32_t)reg(s, rs) | reg(s, rs + 1 > 31 ? 31 : rs + 1) << 32;
        uint64_t desired = (uint32_t)reg(s, rt) | reg(s, rt + 1 > 31 ? 31 : rt + 1) << 32;
        uint64_t old = cas(s, 3, a.host, expected, desired);
        set_reg(s, rs, (uint32_t)old);
        if (rs != 31) set_reg(s, rs + 1, old >> 32);
        return;
    }
    if (pair) {
        uint64_t expected[2] = {reg(s, rs), reg(s, rs + 1 > 31 ? 31 : rs + 1)};
        uint64_t desired[2] = {reg(s, rt), reg(s, rt + 1 > 31 ? 31 : rt + 1)}, old[2];
        aarch64_threaded_cas128(a.host, expected, desired, old, s);
        set_reg(s, rs, old[0]);
        if (rs != 31) set_reg(s, rs + 1, old[1]);
        return;
    }
    uint64_t mask = ones(8u << size);
    if (is_cas) {
        set_reg(s, rs, cas(s, size, a.host, reg(s, rs) & mask, reg(s, rt) & mask));
        return;
    }
    unsigned o3 = (insn >> 15) & 1u, opc = (insn >> 12) & 7u, bits = 8u << size;
    uint64_t operand = reg(s, rs) & mask, old = load_acquire(s, size, a.host);
    for (;;) {
        uint64_t value;
        if (o3) {
            value = operand; // SWP
        } else {
            int64_t sold = (int64_t)(old << (64 - bits)) >> (64 - bits);
            int64_t sop = (int64_t)(operand << (64 - bits)) >> (64 - bits);
            switch (opc) {
            case 0: value = old + operand; break;
            case 1: value = old & ~operand; break;
            case 2: value = old ^ operand; break;
            case 3: value = old | operand; break;
            case 4: value = sold > sop ? old : operand; break;
            case 5: value = sold < sop ? old : operand; break;
            case 6: value = old > operand ? old : operand; break;
            default: value = old < operand ? old : operand; break;
            }
        }
        uint64_t got = cas(s, size, a.host, old, value & mask);
        if (got == old) break;
        old = got;
    }
    set_reg(s, rt, old);
}

GADGET(g_lse_emulate) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    lse_emulate(s, op, pc);
    NEXT();
}

// ---- Making a unit's array --------------------------------------------------------------------------

static void set_op(Op *op, AArch64ThreadedGadget gadget, uint32_t arg) {
    op->gadget = gadget;
    op->arg = arg;
}

static void unsupported(Op *op) { set_op(op, g_trap, FN_TRAP_UNSUPPORTED); }

static void member(Op *op, unsigned f, uint32_t index) { set_op(op, g_exec, index << 8 | f); }

// The families an instruction of data processing is found in, in order.
static const uint8_t matched[] = {
    FAM_logsr, FAM_addsr, FAM_adc, FAM_rmif, FAM_setf, FAM_dp3, FAM_dp2, FAM_dp1, FAM_extr,
    FAM_fp_dp1, FAM_fp_cmp, FAM_fp_cmpz, FAM_fp_imm, FAM_fp_dp2, FAM_fp_csel, FAM_fp_dp3,
    FAM_fix_fromgpr, FAM_fix_togpr,
    FAM_s3same, FAM_s3same_h, FAM_s3extra, FAM_s2misc, FAM_s2misc_h, FAM_sacross, FAM_s3diff,
    FAM_sshift, FAM_sindex, FAM_sperm, FAM_sext, FAM_stbl,
    FAM_c3same, FAM_c3same_h, FAM_c3extra, FAM_c2misc, FAM_c2misc_h, FAM_cpair, FAM_c3diff, FAM_ccopy,
    FAM_cshift, FAM_cindex,
    FAM_aes, FAM_sha3, FAM_sha2, FAM_sha512_3, FAM_crypto4, FAM_xar, FAM_sha512_2, FAM_sm3tt,
};

static void build_family(Op *op, uint32_t insn) {
    for (size_t i = 0; i < sizeof(matched); ++i) {
        unsigned f = matched[i];
        if (!family_matches(f, insn)) continue;
        uint32_t fields = insn;
        // A by-element operation's M is the element register's high bit, which the library's
        // register (v5) has clear, unless the register has 4 bits.
        if ((f == FAM_sindex || f == FAM_cindex) && !element_register_4bits(insn)) fields &= ~(1u << 20);
        return member(op, f, family_index(f, fields));
    }
    unsupported(op);
}

// An instruction translated code runs as it is (decode.h, COPY and PLAIN).
static void build_plain(Op *op, uint32_t insn) {
    unsigned op0 = (insn >> 25) & 0xfu;
    if ((op0 & 0xeu) == 0x8u) { // data processing, immediate
        if ((insn & 0x1f800000u) == 0x12800000u) {
            unsigned opc = (insn >> 29) & 3u, hw = (insn >> 21) & 3u;
            if (opc == 1 || (!(insn >> 31) && hw >= 2)) return unsupported(op);
            return set_op(op, g_move_wide, 0);
        }
        if ((insn & 0x1f800000u) == 0x13000000u) {
            unsigned sf = insn >> 31, n = (insn >> 22) & 1u, immr = (insn >> 16) & 63u, imms = (insn >> 10) & 63u;
            uint64_t wmask, tmask;
            if (((insn >> 29) & 3u) == 3 || sf != n || (!sf && (immr >= 32 || imms >= 32)) ||
                decode_bit_masks(n, imms, immr, 0, sf ? 64 : 32, &wmask, &tmask))
                return unsupported(op);
            return set_op(op, g_bitfield, 0);
        }
        return build_family(op, insn); // EXTR
    }
    if ((op0 & 0xeu) == 0xau) { // system
        if ((insn & 0xfffff01fu) == 0xd503201fu) return insn == 0xd503201fu ? set_op(op, g_nop, 0) : set_op(op, g_hint, 0);
        if ((insn & 0xfffff0ffu) == 0xd503305fu) return set_op(op, g_clrex, 0);
        if ((insn & 0xfffff0ffu) == 0xd50330bfu || insn == 0xd50330ffu) return set_op(op, g_dmb, 0); // DMB, SB
        if ((insn & 0xfff8f01fu) == 0xd500401fu) return member(op, FAM_msrimm, family_index(FAM_msrimm, insn));
        if ((insn & 0xffff0000u) == 0xd53b0000u) return member(op, FAM_mrs3, family_index(FAM_mrs3, insn));
        if ((insn & 0xffff0000u) == 0xd51b0000u) return member(op, FAM_msr3, family_index(FAM_msr3, insn));
        return unsupported(op);
    }
    if ((op0 & 0x7u) == 0x5u) { // data processing, register
        if ((insn & 0x3fe00800u) == 0x1a800000u) return set_op(op, g_csel, 0);
        if ((insn & 0x3fe00410u) == 0x3a400000u) return set_op(op, g_ccmp, 0);
        return build_family(op, insn);
    }
    if ((op0 & 0x7u) == 0x7u) { // SIMD&FP
        if ((insn & 0xff200c00u) == 0x1e200400u) return set_op(op, g_fccmp, 0);
        if ((insn & 0x9ff80400u) == 0x0f000400u) {
            unsigned q = (insn >> 30) & 1u, opbit = (insn >> 29) & 1u, cmode = (insn >> 12) & 15u, o2 = (insn >> 11) & 1u;
            if ((o2 && (cmode != 15 || opbit)) || (cmode == 15 && opbit && !q)) return unsupported(op);
            return set_op(op, g_simd_immediate, 0);
        }
        if ((insn & 0x5f20fc00u) == 0x1e200000u) {
            unsigned opcode = (insn >> 16) & 7u;
            unsigned f = opcode == 2 || opcode == 3 || opcode == 7 ? FAM_fp_fromgpr : FAM_fp_togpr;
            return member(op, f, family_index(f, insn));
        }
        if ((insn & 0x9fe08400u) == 0x0e000400u) { // the copies
            unsigned imm4 = (insn >> 11) & 15u, f = FAM_copy_vv;
            if (!(insn & 1u << 29) && (imm4 == 1 || imm4 == 3)) f = FAM_copy_vg;
            else if (!(insn & 1u << 29) && (imm4 == 5 || imm4 == 7)) f = FAM_copy_gv;
            return member(op, f, family_index(f, insn));
        }
        return build_family(op, insn);
    }
    unsupported(op);
}

static void build_load_store(Op *op, const AArch64Decoded *d, const AArch64TranslateRequest *req) {
    uint32_t insn = d->insn;
    unsigned size = insn >> 30, vec = (insn >> 26) & 1u, opc = (insn >> 22) & 3u, load = (insn >> 22) & 1u;
    WindowForm form = d->form;
    switch (form) {
    case WINDOW_UNSIGNED:
    case WINDOW_IMM9:
    case WINDOW_REGISTER:
        // Encodings that do not exist (shadow_emit.c, emit_window_mem).
        if ((form == WINDOW_IMM9 && (insn & 0xc00u) && !vec && size == 3 && opc == 2) ||
            (form == WINDOW_IMM9 && (insn & 0xc00u) == 0x800u && vec) || (form == WINDOW_REGISTER && !(insn & 1u << 14)))
            return unsupported(op);
        return set_op(op, g_load_store, MEM_ARG(vec ? FAM_m1v : FAM_m1g, form, size | opc << 2));
    case WINDOW_PAIR:
        if (size == 3 || (!vec && size == 1 && !load)) return unsupported(op); // STGP: memory tags
        return set_op(op, g_load_store, MEM_ARG(vec ? FAM_mpv : FAM_mpg, form, size | load << 2));
    case WINDOW_RCPC: return set_op(op, g_load_store, MEM_ARG(FAM_mrcpc, form, size | opc << 2));
    case WINDOW_STRUCT:
        if (!aarch64_struct_bytes(insn)) return unsupported(op);
        if (insn & 1u << 24)
            return set_op(op, g_load_store, MEM_ARG(FAM_msingle, form, (insn >> 30 & 1u) | (insn >> 21 & 3u) << 1 | (insn >> 10 & 63u) << 3));
        return set_op(op, g_load_store, MEM_ARG(FAM_mmult, form, (insn >> 30 & 1u) | (insn >> 22 & 1u) << 1 | (insn >> 10 & 63u) << 2));
    case WINDOW_PLAIN: break;
    }
    unsigned l = (insn >> 22) & 1u, o0 = (insn >> 15) & 1u;
    if ((insn & 0x3f000000u) == 0x08000000u) {
        if ((insn & 0x3fa07c00u) == 0x08a07c00u) return set_op(op, g_load_store, MEM_ARG(FAM_mcas, form, size | l << 2 | o0 << 3));
        if ((insn & 0xbfa07c00u) == 0x08207c00u)
            return set_op(op, g_load_store, MEM_ARG(FAM_mcasp, form, (size & 1u) | l << 1 | o0 << 2));
        if (insn & 1u << 23) { // LDAR, STLR, LDLAR, STLLR
            if ((insn & 0x003f7c00u) != 0x001f7c00u) return unsupported(op);
            return set_op(op, g_load_store, MEM_ARG(FAM_macq, form, size | l << 2 | o0 << 3));
        }
        if ((insn & 1u << 21) && size < 2) return unsupported(op); // no pair of bytes or halfwords
        return set_op(op, g_exclusive, 0);
    }
    if ((insn & 0x3ffffc00u) == 0x38bfc000u) return set_op(op, g_load_store, MEM_ARG(FAM_mldapr, form, size));
    if ((insn & 0x3f200c00u) == 0x38200000u)
        return set_op(op, g_load_store, MEM_ARG(FAM_mlse, form, size | (insn >> 22 & 3u) << 2 | (insn >> 12 & 15u) << 4));
    (void)req;
    unsupported(op);
}

// The operation of the decoded instruction `d`, of a unit made for `req`.
static void build_op(Op *op, const AArch64Decoded *d, const AArch64TranslateRequest *req, uint64_t *pool,
                     unsigned *pool_count) {
    uint32_t insn = d->insn;
    op->insn = insn;
    unsupported(op);
    switch (d->kind) {
    case AARCH64_DECODED_ILLEGAL: return set_op(op, g_trap, FN_TRAP_ILLEGAL);
    case AARCH64_DECODED_LEGACY:
    case AARCH64_DECODED_NOTHING:
    case AARCH64_DECODED_NOP: return set_op(op, g_nop, 0);
    case AARCH64_DECODED_LSE_EMULATE: return set_op(op, g_lse_emulate, 0);
    case AARCH64_DECODED_COPY:
    case AARCH64_DECODED_PLAIN: return build_plain(op, insn);
    case AARCH64_DECODED_DATA_SP: {
        unsigned rd = insn & 31u, rn = (insn >> 5) & 31u, sf = insn >> 31;
        int sets = rd == 31 && (d->logical ? ((insn >> 29) & 3u) != 3 : !((insn >> 29) & 1u));
        int reads = !d->logical && rn == 31;
        // A 32-bit write of WSP from a value, in a window (shadow_emit.c, emit_window_sp).
        if (req->window && sets && !reads && !sf) return set_op(op, g_trap, FN_TRAP_UNSUPPORTED);
        if (d->logical) {
            uint64_t wmask, tmask;
            if ((!sf && (insn >> 22 & 1u)) ||
                decode_bit_masks((insn >> 22) & 1u, (insn >> 10) & 63u, (insn >> 16) & 63u, 1, sf ? 64 : 32, &wmask, &tmask))
                return;
            return set_op(op, g_logical_immediate, 0);
        }
        if ((insn & 0x1f800000u) == 0x11000000u) return set_op(op, g_add_immediate, 0);
        if ((insn >> 22 & 3u) || ((insn >> 10) & 7u) > 4) return; // extended register: shift > 4 does not exist
        return set_op(op, g_add_extended, family_index(FAM_addext, insn) << 8 | FAM_addext);
    }
    case AARCH64_DECODED_ADR: return set_op(op, g_adr, 0);
    case AARCH64_DECODED_B: return set_op(op, g_b, 0);
    case AARCH64_DECODED_BL: return set_op(op, g_bl, 0);
    case AARCH64_DECODED_BCOND: return set_op(op, g_bcond, 0);
    case AARCH64_DECODED_CBZ: return set_op(op, g_cbz, 0);
    case AARCH64_DECODED_TBZ: return set_op(op, g_tbz, 0);
    case AARCH64_DECODED_BR:
    case AARCH64_DECODED_RET: return set_op(op, g_branch_register, 0);
    case AARCH64_DECODED_BLR: return set_op(op, g_branch_register, 1);
    case AARCH64_DECODED_SVC: return set_op(op, g_svc, 0);
    case AARCH64_DECODED_TRAP: return set_op(op, g_trap, d->trap);
    case AARCH64_DECODED_BARRIER: return set_op(op, g_barrier, (uint32_t)d->isb);
    case AARCH64_DECODED_READ_TLS: return set_op(op, g_read_tls, 0);
    case AARCH64_DECODED_WRITE_TLS: return set_op(op, g_write_tls, 0);
    case AARCH64_DECODED_READ_VALUE:
        pool[*pool_count] = d->value;
        return set_op(op, g_read_value, (*pool_count)++);
    case AARCH64_DECODED_IC_IVAU: return set_op(op, g_ic_ivau, 0);
    case AARCH64_DECODED_DC_ZVA: return set_op(op, g_dc_zva, 0);
    case AARCH64_DECODED_LITERAL: {
        unsigned vec = (insn >> 26) & 1u, opc = insn >> 30;
        static const uint8_t general[3] = {2 | 1 << 2, 3 | 1 << 2, 2 | 2 << 2}, simd[3] = {2 | 1 << 2, 3 | 1 << 2, 0 | 3 << 2};
        return set_op(op, g_literal, MEM_ARG(vec ? FAM_m1v : FAM_m1g, 0, vec ? simd[opc] : general[opc]));
    }
    case AARCH64_DECODED_MEM: return build_load_store(op, d, req);
    case AARCH64_DECODED_SVE_SME: return;
    }
}

int aarch64_threaded_translate_page(const AArch64TranslateRequest *req, AArch64TranslateResult *out) {
    size_t most = sizeof(ThreadedUnit) + UNIT_OPS * sizeof(Op) + POOL_MAX * sizeof(uint64_t);
    unsigned char *code = calloc(1, most);
    AArch64CompactOffsets *offsets = malloc(sizeof(*offsets));
    if (!code || !offsets) {
        free(code);
        free(offsets);
        return -1;
    }
    ThreadedUnit *unit = (ThreadedUnit *)code;
    *unit = (ThreadedUnit){.window = (uint8_t)req->window, .shift = (uint8_t)req->window_shift,
                           .redirect = (uint8_t)(req->redirect_low_window != 0), .fixed_bias = req->fixed_bias};
    Op *ops = (Op *)(unit + 1);
    uint64_t *pool = (uint64_t *)(ops + UNIT_OPS);
    unsigned pool_count = 0;
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
        AArch64Decoded d;
        aarch64_decode(req->source[w], req->guest_page + w * 4, req->isa, req->cpu, &d);
        build_op(&ops[w], &d, req, pool, &pool_count);
    }
    set_op(&ops[FN_CODE_WORDS], g_end, 0);
    // Operation w is (1 + w) operations of 16 bytes, 4 words each, from the start.
    for (size_t g = 0; g < FN_OFFSET_GROUP_COUNT; ++g) offsets->base[g] = (uint16_t)(4 * (1 + g * FN_OFFSET_GROUP_WORDS));
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) offsets->delta[w] = (uint8_t)(4 * (w % FN_OFFSET_GROUP_WORDS));
    size_t bytes = (sizeof(ThreadedUnit) + UNIT_OPS * sizeof(Op) + pool_count * sizeof(uint64_t) + 15) & ~(size_t)15;
    *out = (AArch64TranslateResult){
        .code = (uint32_t *)code, .code_bytes = bytes, .main_code_bytes = bytes, .offsets = {.compact = offsets},
    };
    return 0;
}

// ---- The loop -------------------------------------------------------------------------------------

static _Thread_local AArch64ThreadState *current_state;

AArch64ThreadState *aarch64_threaded_current(void) { return current_state; }

int aarch64_threaded_holds(uintptr_t pc) {
    return pc - (uintptr_t)aarch64_threaded_code_begin < (uintptr_t)(aarch64_threaded_code_end - aarch64_threaded_code_begin);
}

void aarch64_threaded_load(AArch64ThreadState *s) {
    AArch64ThreadedRegs *t = &s->threaded;
    memcpy(t->x, s->saved_x, sizeof(s->saved_x));
    t->x[18] = s->virt_x[0];
    t->x[26] = s->virt_x[1];
    t->x[27] = s->virt_x[2];
    t->x[28] = s->virt_x[3];
    t->x[31] = 0;
    t->sp = s->saved_sp;
    t->nzcv = s->saved_nzcv & UINT64_C(0xf0000000);
    t->fpcr = s->saved_fpcr;
    t->fpsr = s->saved_fpsr;
    memcpy(t->v, s->saved_v, sizeof(t->v));
    t->active = 1;
}

void aarch64_threaded_save(AArch64ThreadState *s) {
    AArch64ThreadedRegs *t = &s->threaded;
    memcpy(s->saved_x, t->x, sizeof(s->saved_x));
    s->virt_x[0] = t->x[18];
    s->virt_x[1] = t->x[26];
    s->virt_x[2] = t->x[27];
    s->virt_x[3] = t->x[28];
    s->saved_sp = t->sp;
    s->saved_nzcv = t->nzcv;
    s->saved_fpcr = t->fpcr;
    s->saved_fpsr = t->fpsr;
    memcpy(s->saved_v, t->v, sizeof(t->v));
    t->active = 0;
}

uintptr_t aarch64_threaded_run(AArch64ThreadState *s) {
    current_state = s;
    aarch64_threaded_load(s);
    for (;;) {
        uint64_t pc = s->threaded.pc;
        const Op *op = aarch64_shadow_threaded_lookup(s, pc);
        uintptr_t next = op->gadget(s, op, pc);
        if (next) return next;
    }
}
