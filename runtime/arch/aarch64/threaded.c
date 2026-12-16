// The threaded tier (threaded.h; refactor/32-no-jit.md, section 4.4, milestone M1): the arrays of
// operations made from the front end's decoding (decode.h), the generic gadgets that run them, and
// the loop a thread of the tier runs in.
//
// An array is a unit's header (ThreadedUnit: the window it was made for), one operation for each
// of the unit's FN_CODE_WORDS instructions, one more that goes on at the next unit, and a pool of
// the 64-bit values operations need (including logical immediates). Every operation has the same size, so
// a branch within the unit goes to op + (target - pc) / 4 at once; a branch out of it uses the fixed
// layout of the published page. Misses and ISB go through aarch64_shadow_threaded_lookup.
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
void aarch64_threaded_read_q(uintptr_t host, void *v, AArch64ThreadState *state);
unsigned aarch64_threaded_compare_run(uintptr_t left, uintptr_t right, unsigned char *pair, size_t limit,
                                     uint64_t *const regs[6], const _Atomic int *pending, AArch64ThreadState *state);
void aarch64_threaded_write_q(uintptr_t host, const void *v, AArch64ThreadState *state);
uint64_t aarch64_threaded_zero_mask(const void *src, void *mask, void *out);
uint64_t aarch64_threaded_load_delta(uintptr_t table, uint32_t index, AArch64ThreadState *state);
uint64_t aarch64_threaded_read8(uintptr_t host, AArch64ThreadState *state);
void aarch64_threaded_write8(uintptr_t host, uint64_t value, AArch64ThreadState *state);
uint64_t aarch64_threaded_read16(uintptr_t host, AArch64ThreadState *state);
void aarch64_threaded_write16(uintptr_t host, uint64_t value, AArch64ThreadState *state);
uint64_t aarch64_threaded_read32(uintptr_t host, AArch64ThreadState *state);
void aarch64_threaded_write32(uintptr_t host, uint64_t value, AArch64ThreadState *state);
uint64_t aarch64_threaded_read64(uintptr_t host, AArch64ThreadState *state);
void aarch64_threaded_write64(uintptr_t host, uint64_t value, AArch64ThreadState *state);
uint64_t aarch64_threaded_load8(uintptr_t host, AArch64ThreadState *state);
uint64_t aarch64_threaded_load16(uintptr_t host, AArch64ThreadState *state);
uint64_t aarch64_threaded_load32(uintptr_t host, AArch64ThreadState *state);
uint64_t aarch64_threaded_load64(uintptr_t host, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas8(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas16(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas32(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
uint64_t aarch64_threaded_cas64(uintptr_t host, uint64_t expected, uint64_t desired, AArch64ThreadState *state);
void aarch64_threaded_cas128(uintptr_t host, const uint64_t expected[2], const uint64_t desired[2], uint64_t old[2],
                             AArch64ThreadState *state);
void aarch64_threaded_push_frame(uintptr_t host, const uint64_t pair[2], AArch64ThreadState *state);
void aarch64_threaded_pop_frame(uintptr_t host, uint64_t pair[2], AArch64ThreadState *state);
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
    uint8_t has_reads;
    uint8_t pad[4];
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

static inline void link_call(State *s, const Op *op, uint64_t pc) {
    AArch64ThreadedCache *cache = &s->threaded.cache;
    s->threaded.x[30] = pc + 4;
    // The final word's successor is a sentinel, not the next unit's first operation.
    uint64_t gen = ((pc + 4) & (FN_CODE_SIZE - 1)) ? cache->generation : 0;
    cache->returns[cache->top++ % FN_THREADED_RETURNS] =
        (AArch64ThreadedTarget){pc + 4, gen, (uintptr_t)(op + 1)};
}

// Keep the existing pin across a hit. It protects every bank published since entry,
// including the page read below. Never dereference a cached address before validating
// the live slot: an earlier pin may have been dropped and its bank reclaimed.
static inline AArch64ShadowPage *threaded_published_page(const State *s, uint64_t pc) {
    _Atomic(AArch64ShadowPage *) *table = (_Atomic(AArch64ShadowPage *) *)s->table_base;
    uint64_t u = pc >> FN_CODE_SHIFT;
    size_t base = (size_t)((u ^ (u >> FN_TABLE_BITS)) & (FN_TABLE_SIZE - 1)) * FN_TABLE_WAYS;
    uint64_t guest_page = pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    for (size_t w = 0; w < FN_TABLE_WAYS; ++w) {
        AArch64ShadowPage *page = atomic_load_explicit(&table[base + w], memory_order_acquire);
        if (page && page->guest_page == guest_page) return page;
    }
    return NULL;
}

static inline const Op *published_target(State *s, uint64_t pc, const AArch64ThreadedTarget *hint) {
    AArch64ThreadedCache *cache = &s->threaded.cache;
    if ((pc & 3) || s->sync_hi ||
        atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed) ||
        atomic_load_explicit(&s->shadow_reentry, memory_order_relaxed)) return NULL;
    AArch64ShadowPage *page = threaded_published_page(s, pc);
    if (!page) return NULL;
    cache->generation = page->generation;
    if (hint && hint->pc == pc && hint->generation && page->generation == hint->generation)
        return (const Op *)hint->op;
    // threaded_translate_page emits one header and exactly one Op per
    // guest word, including interior entries of fused sequences.
    size_t word = (pc & (FN_CODE_SIZE - 1)) >> 2;
    return (const Op *)(page->shadow_base + sizeof(ThreadedUnit)) + word;
}

// Return a local entry without a table read, or follow a live publication.
static inline const Op *branch_target(State *s, const Op *op, uint64_t pc, uint64_t to,
                                      const AArch64ThreadedTarget *hint) {
    if (!((to ^ pc) & ~(uint64_t)(FN_CODE_SIZE - 4)) &&
        (to > pc || !atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed)))
        return op + ((int64_t)(to - pc) >> 2);
    return published_target(s, to, hint);
}

#define GO_HINT(to, hint)                                                                                    \
    do {                                                                                                     \
        uint64_t to_ = (to);                                                                                 \
        const Op *hit_ = branch_target(s, op, pc, to_, hint);                                                \
        if (hit_) TAIL hit_->gadget(s, hit_, to_);                                                           \
        s->threaded.pc = to_;                                                                                \
        return 0;                                                                                            \
    } while (0)

#define GO(to) GO_HINT(to, NULL)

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

// Bit i of each condition is its truth value for NZCV = i. Even conditions
// are Z, C, N, V, C && !Z, N == V, N == V && !Z, true. NV is also true.
static uint16_t condition_mask(unsigned cond) {
    static const uint16_t masks[16] = {
        0xf0f0, 0x0f0f, 0xcccc, 0x3333, 0xff00, 0x00ff, 0xaaaa, 0x5555,
        0x0c0c, 0xf3f3, 0xaa55, 0x55aa, 0x0a05, 0xf5fa, 0xffff, 0xffff,
    };
    return masks[cond];
}

static int condition_holds(uint64_t nzcv, unsigned cond) {
    return (condition_mask(cond) >> ((nzcv >> 28) & 15u)) & 1;
}

// This tier runs on AArch64. Capture all four flags in the same asm as
// the operation, including for compares whose result register is ZR.
static inline uint64_t flagged_arithmetic(uint64_t a, uint64_t b, unsigned sub, int sf, uint64_t *nzcv) {
    uint64_t result, flags;
    if (sf) {
        if (sub) __asm__("subs %0, %2, %3\n\tmrs %1, nzcv" : "=r"(result), "=r"(flags) : "r"(a), "r"(b) : "cc");
        else __asm__("adds %0, %2, %3\n\tmrs %1, nzcv" : "=r"(result), "=r"(flags) : "r"(a), "r"(b) : "cc");
    } else {
        if (sub) __asm__("subs %w0, %w2, %w3\n\tmrs %1, nzcv" : "=r"(result), "=r"(flags) : "r"(a), "r"(b) : "cc");
        else __asm__("adds %w0, %w2, %w3\n\tmrs %1, nzcv" : "=r"(result), "=r"(flags) : "r"(a), "r"(b) : "cc");
    }
    *nzcv = flags;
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
    const Op *next = published_target(s, pc, NULL);
    if (next) TAIL next->gadget(s, next, pc);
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
GADGET(g_ret) {
    AArch64ThreadedCache *cache = &s->threaded.cache;
    const AArch64ThreadedTarget *hint = &cache->returns[--cache->top % FN_THREADED_RETURNS];
    GO_HINT(reg(s, (op->insn >> 5) & 31u), hint);
}

GADGET(g_branch_register) {
    uint64_t target = reg(s, (op->insn >> 5) & 31u);
    if (op->arg) link_call(s, op, pc);
    GO(target);
}

static inline uint64_t adr_value(uint32_t insn, uint64_t pc) {
    uint32_t imm = (((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3u);
    int64_t off = aarch64_sign_extend(imm, 21);
    return (insn & 0x80000000u) ? ((pc & ~(uint64_t)4095u) + (uint64_t)(off * 4096)) : (pc + (uint64_t)off);
}

GADGET(g_adr) {
    set_reg(s, op->insn & 31u, adr_value(op->insn, pc));
    NEXT();
}

// MRS of CTR_EL0 or an ID register: the value in the unit's pool (arg: its index).
GADGET(g_read_value) {
    set_reg(s, op->insn & 31u, pool_of(unit_of(op, pc))[op->arg]);
    NEXT();
}

// Even within the same unit a thread may still be running a retired
// translation. Re-enter at the load if the source publication changed.
GADGET(g_constant) {
    AArch64ShadowPage *page = threaded_published_page(s, pc);
    if (!page || page->generation != s->threaded.cache.generation) {
        s->threaded.pc = pc;
        return 0;
    }
    TAIL g_read_value(s, op, pc);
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

// Logical immediate form of DecodeBitMasks. Reject reserved encodings.
static int logical_mask(unsigned n, unsigned imms, unsigned immr, unsigned width, uint64_t *wmask) {
    unsigned combined = n << 6 | (~imms & 63u);
    if (!combined) return -1;
    unsigned len = 31u - (unsigned)__builtin_clz(combined);
    if (len < 1) return -1;
    unsigned levels = (1u << len) - 1, esize = 1u << len;
    if (esize > width || (imms & levels) == levels) return -1;
    unsigned s_ = imms & levels, r = immr & levels;
    *wmask = replicate(rotate_right(ones(s_ + 1), r, esize), esize, width);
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
// Move the source field to the top, extend it, then position it.
// All shifts are in [0, 63], even for a whole-register field.
GADGET(g_bitfield) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, opc = (insn >> 29) & 3u;
    unsigned left = op->arg & 63u, right = (op->arg >> 6) & 63u, pos = op->arg >> 12;
    uint64_t src = reg(s, (insn >> 5) & 31u) << left;
    uint64_t field = opc ? src >> right : (uint64_t)((int64_t)src >> right);
    uint64_t value = field << pos;
    if (opc == 1) value |= reg(s, rd) & ~((UINT64_MAX >> right) << pos);
    set_reg_sf(s, rd, value, insn >> 31);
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
        flagged_arithmetic(reg(s, (insn >> 5) & 31u), b, (unsigned)subtract, sf, &nzcv);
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
    uint64_t imm = (uint64_t)((insn >> 10) & 0xfffu) << ((insn >> 22) & 1u ? 12 : 0);
    int sets = rd == 31 && !flags;
    s->threaded.pc = pc;
    uint64_t a = sp_operand(s, rn, sets);
    uint64_t value = flags ? flagged_arithmetic(a, imm, (unsigned)subtract, sf, &s->threaded.nzcv)
                           : (subtract ? a - imm : a + imm);
    if (!sf) value = (uint32_t)value;
    if (sets) sp_result(s, unit_of(op, pc), rn, value);
    else set_reg(s, rd, value);
    NEXT();
}

GADGET(g_logical_immediate) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, opc = (insn >> 29) & 3u;
    int sf = (int)(insn >> 31);
    uint64_t imm = pool_of(unit_of(op, pc))[op->arg], a = reg(s, (insn >> 5) & 31u), value;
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

// ADD Xd, Xn, Wm, {U,S}XTW #shift. SP and flags still use the library.
GADGET(g_add_word) {
    uint32_t insn = op->insn;
    uint32_t word = (uint32_t)reg(s, (insn >> 16) & 31u);
    uint64_t ext = insn & (1u << 15) ? (uint64_t)(int32_t)word : word;
    set_reg(s, insn & 31u, reg(s, (insn >> 5) & 31u) + (ext << op->arg));
    NEXT();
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

// Plain LDR[B/H]/STR[B/H] with no writeback. Keep the actual access in
// threaded_exec.S, including loads into ZR (they can still fault).
static inline uint64_t scalar_read(State *s, unsigned size, uintptr_t host) {
    switch (size) {
    case 0: return aarch64_threaded_read8(host, s);
    case 1: return aarch64_threaded_read16(host, s);
    case 2: return aarch64_threaded_read32(host, s);
    default: return aarch64_threaded_read64(host, s);
    }
}

static inline void scalar_access(State *s, uint32_t insn, uintptr_t host) {
    unsigned rt = insn & 31u, size = insn >> 30;
    if (insn & (1u << 22)) {
        set_reg(s, rt, scalar_read(s, size, host));
    } else {
        uint64_t value = reg(s, rt);
        switch (size) {
        case 0: aarch64_threaded_write8(host, value, s); break;
        case 1: aarch64_threaded_write16(host, value, s); break;
        case 2: aarch64_threaded_write32(host, value, s); break;
        default: aarch64_threaded_write64(host, value, s); break;
        }
    }
}

GADGET(g_scalar) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), op->insn, (WindowForm)op->arg, 0, &a);
    scalar_access(s, op->insn, a.host);
    NEXT();
}

static inline uint64_t scalar_offset(uint32_t insn) {
    if (!(insn & (1u << 24))) return (uint64_t)aarch64_sign_extend((insn >> 12) & 511u, 9);
    return ((insn >> 10) & 4095u) << (insn >> 30);
}

// Same base and immediate offsets. Reuse only the address bias, never page
// permissions or data. A new chunk (or a wrap in a 4 GiB window) restarts
// at that instruction's independent entry. No guest access is widened.
GADGET(g_memory_run) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned rn = (op->insn >> 5) & 31u;
    uint64_t base = rn == 31 ? s->threaded.sp : reg(s, rn);
    uint64_t first = base + scalar_offset(op->insn);
    s->threaded.pc = pc;
    int host_sp = rn == 31 && u->window;
    uintptr_t bias = host_sp ? 0 : host_of(s, u, base, first) - first;
    uint64_t mask = 0;
    if (!host_sp && u->window == AARCH64_WINDOW_CHUNKED) mask = UINT64_MAX << u->shift;
    if (!host_sp && u->window == AARCH64_WINDOW_LINEAR_4G) mask = UINT64_MAX << 32;
    const Op *end = op + op->arg;
    do {
        uint64_t ea = base + scalar_offset(op->insn);
        if ((ea ^ first) & mask) break;
        s->threaded.pc = pc;
        scalar_access(s, op->insn, ea + bias);
        ++op;
        pc += 4;
    } while (op != end);
    TAIL op->gadget(s, op, pc);
}

static inline void integer_pair(State *s, uint32_t insn, uintptr_t host) {
    unsigned rt = insn & 31u, rt2 = (insn >> 10) & 31u;
    if (rt2 == rt + 1 && rt2 != 31) {
        if (insn & (1u << 22)) aarch64_threaded_pop_frame(host, &s->threaded.x[rt], s);
        else aarch64_threaded_push_frame(host, &s->threaded.x[rt], s);
    } else if (insn & (1u << 22)) {
        uint64_t pair[2];
        aarch64_threaded_pop_frame(host, pair, s);
        set_reg(s, rt, pair[0]);
        set_reg(s, rt2, pair[1]);
    } else {
        uint64_t pair[2] = {reg(s, rt), reg(s, rt2)};
        aarch64_threaded_push_frame(host, pair, s);
    }
}

// X pairs with signed offset, or stack push/pop. Commit SP only after
// the original pair access succeeds, just as in g_frame_pair.
GADGET(g_integer_pair) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), op->insn, WINDOW_PAIR, 0, &a);
    integer_pair(s, op->insn, a.host);
    write_back(s, op->insn, &a);
    NEXT();
}

// The window keeps SP as a host address. Carry it across a bounded run
// of independent pair accesses, publishing each writeback before the next
// fault site. In a fixed program redirection still depends on the old SP.
GADGET(g_stack_run) {
    const ThreadedUnit *u = unit_of(op, pc);
    const Op *end = op + op->arg;
    uint64_t sp = s->threaded.sp;
    do {
        if (sp & 15u) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
        uint32_t pair = op->insn;
        uint64_t offset = (uint64_t)aarch64_sign_extend((pair >> 15) & 127u, 7) * 8;
        uint64_t ea = (pair & (1u << 24)) ? sp + offset : sp;
        s->threaded.pc = pc;
        integer_pair(s, pair, u->window ? ea : host_of(s, u, sp, ea));
        if (pair & (1u << 23)) {
            sp += offset;
            s->threaded.sp = sp;
        }
        ++op;
        pc += 4;
    } while (op != end);
    TAIL op->gadget(s, op, pc);
}

// ---- Short runs within one unit ---------------------------------------------------------------

// ADRP followed by ADD. Both destinations may be live after the pair.
GADGET(g_page_address) {
    uint64_t page = adr_value(op->insn, pc);
    set_reg(s, op->insn & 31u, page);
    set_reg(s, op[1].insn & 31u, page + op->arg);
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// ADR/ADRP followed by an immediate access through its destination.
// Leave the computed base visible if address translation or the access faults.
GADGET(g_address_access) {
    uint64_t base = adr_value(op->insn, pc);
    uint32_t access = op[1].insn;
    set_reg(s, op->insn & 31u, base);
    s->threaded.pc = pc + 4;
    scalar_access(s, access, host_of(s, unit_of(op, pc), base, base + scalar_offset(access)));
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// LDP cursor,end; MOV saved,base; CMP; B.EQ; ADD; STR; LDR.
// On the fallthrough the store has the first load's exact address.
// The final read may alias it and always uses its own translation.
GADGET(g_cursor_access) {
    const ThreadedUnit *u = unit_of(op, pc);
    uint32_t pair = op->insn, add = op[4].insn, load = op[6].insn;
    uint64_t base = reg(s, (pair >> 5) & 31u);
    uint64_t slot = base + ((pair >> 15) & 63u) * 8;
    s->threaded.pc = pc;
    uintptr_t host = host_of(s, u, base, slot);
    uint64_t values[2];
    aarch64_threaded_pop_frame(host, values, s);
    set_reg(s, pair & 31u, values[0]);
    set_reg(s, (pair >> 10) & 31u, values[1]);
    set_reg(s, op[1].insn & 31u, base);
    flagged_arithmetic(values[0], values[1], 1, 1, &s->threaded.nzcv);
    if (values[0] == values[1]) TAIL g_bcond(s, op + 3, pc + 12);
    uint64_t next = values[0] + ((add >> 10) & 4095u);
    set_reg(s, add & 31u, next);
    s->threaded.pc = pc + 20;
    aarch64_threaded_write64(host, next, s);
    s->threaded.pc = pc + 24;
    scalar_access(s, load, host_of(s, u, values[0], values[0] + scalar_offset(load)));
    TAIL op[7].gadget(s, op + 7, pc + 28);
}

// Flag-setting arithmetic immediately feeding B.cond. Commit all flags
// even when the branch only reads one. Poll back edges at the B.cond.
static inline void flags_result(State *s, uint32_t insn, uint64_t rhs) {
    unsigned sub = (insn >> 30) & 1u;
    uint64_t value = flagged_arithmetic(reg(s, (insn >> 5) & 31u), rhs, sub, insn >> 31, &s->threaded.nzcv);
    set_reg(s, insn & 31u, value);
}

GADGET(g_flags_branch) {
    flags_result(s, op->insn, op->arg);
    TAIL g_bcond(s, op + 1, pc + 4);
}

GADGET(g_compare_branch) {
    flags_result(s, op->insn, reg(s, op->arg));
    TAIL g_bcond(s, op + 1, pc + 4);
}

// Both successors are in the current unit (fallthrough may be its sentinel).
// The branch slot packs a signed displacement and a truth table. A pending
// interrupt on a taken back edge must observe the committed destination PC.
// Keep fallthrough separate so it can dispatch without waiting for a
// flag-dependent select of the next operation's address.
#define FINISH_LOCAL(skip)                                                                                   \
    do {                                                                                                     \
        const Op *branch_ = op + (skip);                                                                     \
        unsigned flags_ = (unsigned)(s->threaded.nzcv >> 28) & 15u;                                          \
        if (!(branch_->arg & (1u << flags_))) {                                                              \
            const Op *next_ = branch_ + 1;                                                                   \
            TAIL next_->gadget(s, next_, pc + ((skip) + 1) * 4);                                             \
        }                                                                                                    \
        int step_ = (int32_t)branch_->arg >> 16;                                                             \
        uint64_t target_ = pc + (skip) * 4 + (uint64_t)(step_ * 4);                                          \
        if (step_ <= 0 && atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed)) {      \
            s->threaded.pc = target_;                                                                        \
            return 0;                                                                                        \
        }                                                                                                    \
        const Op *at_ = branch_ + step_;                                                                     \
        TAIL at_->gadget(s, at_, target_);                                                                   \
    } while (0)

GADGET(g_local_flags) {
    flags_result(s, op->insn, op->arg);
    FINISH_LOCAL(1);
}

GADGET(g_local_compare) {
    uint32_t cmp = op->insn;
    flagged_arithmetic(reg(s, (cmp >> 5) & 31u), reg(s, op->arg), 1, cmp >> 31, &s->threaded.nzcv);
    FINISH_LOCAL(1);
}

// LDR[B/H] or LDR W/X, CMP, B.cond. Commit the load only after the
// original fault site succeeds. The load and compare widths may differ.
GADGET(g_load_compare) {
    uint32_t insn = op->insn;
    if (misaligned_sp(s, insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), insn, (WindowForm)op->arg, 0, &a);
    unsigned rt = insn & 31u;
    uint64_t value = scalar_read(s, insn >> 30, a.host);
    s->threaded.x[rt] = value; // translation excluded ZR
    uint32_t cmp = op[1].insn;
    unsigned rn = (cmp >> 5) & 31u, rm = (cmp >> 16) & 31u;
    flagged_arithmetic(rn == rt ? value : reg(s, rn), rm == rt ? value : reg(s, rm),
                       1, cmp >> 31, &s->threaded.nzcv);
    FINISH_LOCAL(2);
}

// A repeated access may reuse the bias only within one 4 KiB span.
// Return zero for a window smaller than this granule.
static inline size_t loop_bytes(const ThreadedUnit *u, uint64_t addr) {
    const unsigned size = 1u << GUEST_WINDOW_PAGE_SHIFT;
    if (u->window == AARCH64_WINDOW_CHUNKED && u->shift < GUEST_WINDOW_PAGE_SHIFT) return 0;
    return size - (addr & (size - 1));
}

static inline size_t common_bytes(const ThreadedUnit *u, uint64_t a, uint64_t b) {
    size_t x = loop_bytes(u, a), y = loop_bytes(u, b);
    return x < y ? x : y;
}

// LoopControl is read by the bulk helpers in threaded_exec.S. The span
// limits bias reuse, not the guest count or its unsigned branch condition.
typedef struct {
    uint64_t *count, *flags;
    const _Atomic int *pending;
    size_t groups;
} LoopControl;
_Static_assert(offsetof(LoopControl, groups) == 24 && sizeof(LoopControl) == 32, "bulk loop ABI");

static inline LoopControl loop_control(State *s, unsigned n, size_t groups) {
    return (LoopControl){&s->threaded.x[n], &s->threaded.nzcv, &s->threaded.interrupt_pending,
                         groups ? groups : 1};
}

void aarch64_threaded_copy_q_run(uintptr_t dst, uintptr_t src, void *v, uint64_t *to, uint64_t *from,
                                 uint64_t *pc, State *s, const LoopControl *loop);
void aarch64_threaded_fill64(uintptr_t host, const void *v, uint64_t *pc, State *s, uint64_t *dst,
                             const LoopControl *loop);
void aarch64_threaded_zva_run(uintptr_t host, uint64_t *dst, const LoopControl *loop, State *s);
void aarch64_threaded_copy_pairs(uintptr_t dst, uintptr_t src, uint64_t *pairs, uint64_t *to, uint64_t *from,
                                 uint64_t *pc, State *s, const LoopControl *loop);

// LDR Qv,[Xs],#16; SUBS Xn,Xn,#1; STR Qv,[Xd],#16; B.NE.
// The guest sees the updated vector, source and flags on a store fault.
GADGET(g_vector_copy) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned src = (op->insn >> 5) & 31u, dst = (op[2].insn >> 5) & 31u;
    unsigned char *v = s->threaded.v[op->insn & 31u];
    uint64_t from = reg(s, src);
    s->threaded.pc = pc;
    uintptr_t in = host_of(s, u, from, from);
    aarch64_threaded_read_q(in, v, s);
    set_reg(s, src, from + 16);
    flags_result(s, op[1].insn, 1);
    s->threaded.pc = pc + 8;
    uint64_t to = reg(s, dst);
    uintptr_t out = host_of(s, u, to, to);
    aarch64_threaded_write_q(out, v, s);
    set_reg(s, dst, to + 16);
    unsigned n = op[1].insn & 31u;
    size_t groups = common_bytes(u, to, from) / 16;
    if (groups > 1 && src != dst && src != n && dst != n && reg(s, n) &&
        !atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed)) {
        LoopControl loop = loop_control(s, n, groups - 1);
        aarch64_threaded_copy_q_run(out + 16, in + 16, v, &s->threaded.x[dst], &s->threaded.x[src],
                                    &s->threaded.pc, s, &loop);
    }
    TAIL g_bcond(s, op + 3, pc + 12);
}

// Check the starting addresses of all the accesses before grouping them.
// The CPU still checks each individual access, including any page crossing.
static inline int same_bias(const ThreadedUnit *u, uint64_t first, uint64_t last) {
    if (u->window == AARCH64_WINDOW_CHUNKED) return !((first ^ last) >> u->shift);
    if (u->window == AARCH64_WINDOW_LINEAR_4G) return !((first ^ last) >> 32);
    return 1; // Linear, or fixed with redirection decided by the unchanged base.
}

GADGET(g_zva_run) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned dst = op->insn & 31u;
    uint64_t to = reg(s, dst) + 64;
    set_reg(s, dst, to);
    s->threaded.pc = pc + 4;
    LoopControl loop = loop_control(s, op[2].insn & 31u, loop_bytes(u, to) / 64);
    aarch64_threaded_zva_run(host_of(s, u, to, to), &s->threaded.x[dst], &loop, s);
    TAIL g_bcond(s, op + 3, pc + 12);
}

// Offset addressing selects the fixed low window by the old base.
// Do not continue if the first access already crossed that boundary.
static inline size_t bulk_groups(const ThreadedUnit *u, uint64_t base, unsigned offset) {
    if (u->redirect && ((base ^ (base + offset)) >> 32)) return 0;
    return loop_bytes(u, base + offset) / 64;
}

GADGET(g_fill_run);
GADGET(g_pairs_run);

GADGET(g_fill64) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned dst = (op->insn >> 5) & 31u;
    uint64_t to = reg(s, dst);
    if (!same_bias(u, to + 32, to + 64)) TAIL g_load_store(s, op, pc);
    s->threaded.pc = pc;
    LoopControl loop;
    int run = op->gadget == g_fill_run;
    if (run) loop = loop_control(s, op[2].insn & 31u, bulk_groups(u, to, 32));
    aarch64_threaded_fill64(host_of(s, u, to, to + 32), s->threaded.v[op->insn & 31u],
                            &s->threaded.pc, s, &s->threaded.x[dst], run ? &loop : NULL);
    if (run) TAIL g_bcond(s, op + 3, pc + 12);
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

GADGET(g_copy_pairs) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned dst = (op->insn >> 5) & 31u, src = (op[1].insn >> 5) & 31u;
    uint64_t to = reg(s, dst), from = reg(s, src);
    if (!same_bias(u, to + 16, to + 64) || !same_bias(u, from + 16, from + 64))
        TAIL g_integer_pair(s, op, pc);
    uint64_t *pairs = &s->threaded.x[op->insn & 31u];
    s->threaded.pc = pc;
    uintptr_t out = host_of(s, u, to, to + 16);
    aarch64_threaded_push_frame(out, pairs, s);
    // Even the source delta table lookup may fault. Resolve it only now.
    s->threaded.pc = pc + 4;
    uintptr_t in = host_of(s, u, from, from + 16);
    LoopControl loop;
    int run = op->gadget == g_pairs_run;
    if (run) {
        size_t a = bulk_groups(u, to, 16), b = bulk_groups(u, from, 16);
        loop = loop_control(s, op[8].insn & 31u, a < b ? a : b);
    }
    aarch64_threaded_copy_pairs(out, in, pairs, &s->threaded.x[dst], &s->threaded.x[src],
                                &s->threaded.pc, s, run ? &loop : NULL);
    if (run) TAIL g_bcond(s, op + 9, pc + 36);
    TAIL op[8].gadget(s, op + 8, pc + 32);
}

GADGET(g_fill_run) { TAIL g_fill64(s, op, pc); }
GADGET(g_pairs_run) { TAIL g_copy_pairs(s, op, pc); }

// Keep exactly the guest's read width. These scans can finish immediately
// before an inaccessible byte. Neither the word nor the vector path looks
// ahead to the next iteration.
GADGET(g_vector_zero) {
    unsigned src = (op->insn >> 5) & 31u, mask = op->insn & 31u, out = op[1].insn & 31u;
    uint64_t found = aarch64_threaded_zero_mask(s->threaded.v[src], s->threaded.v[mask], s->threaded.v[out]);
    set_reg(s, op[2].insn & 31u, found);
    TAIL op[3].gadget(s, op + 3, pc + 12);
}

// Zero detection with ADD/BIC/TST or SUB/ORR/BICS. Keep all intermediate
// writes, including when one of the inputs aliases a destination.
GADGET(g_word_scan) {
    unsigned word = op->insn & 31u, rn = (op->insn >> 5) & 31u;
    uint64_t addr = reg(s, rn);
    s->threaded.pc = pc;
    set_reg(s, word, aarch64_threaded_read64(host_of(s, unit_of(op, pc), addr, addr), s));
    unsigned count = op->arg;
    if (count == 5) {
        uint32_t eor = op[1].insn;
        set_reg(s, word, reg(s, (eor >> 5) & 31u) ^ reg(s, (eor >> 16) & 31u));
    }
    uint32_t add = op[count - 3].insn;
    unsigned tmp = add & 31u;
    uint64_t lhs = reg(s, (add >> 5) & 31u), rhs = reg(s, (add >> 16) & 31u), bits;
    if (add & (1u << 30)) {
        set_reg(s, tmp, lhs - rhs);
        set_reg(s, word, reg(s, tmp) | reg(s, word));
        bits = reg(s, (op[count - 1].insn >> 5) & 31u) & ~reg(s, word);
    } else {
        set_reg(s, tmp, lhs + rhs);
        set_reg(s, word, reg(s, tmp) & ~reg(s, word));
        bits = reg(s, word) & UINT64_C(0x8080808080808080);
    }
    s->threaded.nzcv = ((bits >> 63) << 31) | ((uint64_t)!bits << 30);
    TAIL op[count].gadget(s, op + count, pc + count * 4);
}

// Two byte reads, post-incremented or indexed by the same register.
// Commit the first before even resolving the second address.
GADGET(g_byte_pair) {
    const ThreadedUnit *u = unit_of(op, pc);
    for (int i = 0; i < 2; ++i) {
        uint32_t insn = op[i].insn;
        unsigned base = (insn >> 5) & 31u;
        uint64_t addr = reg(s, base);
        if (op->arg) addr += reg(s, (insn >> 16) & 31u);
        s->threaded.pc = pc + i * 4;
        set_reg(s, insn & 31u, aarch64_threaded_read8(host_of(s, u, addr, addr), s));
        if (!op->arg) set_reg(s, base, addr + 1);
    }
    if (!op->arg) TAIL op[2].gadget(s, op + 2, pc + 8);
    unsigned index = (op->insn >> 16) & 31u;
    set_reg(s, index, reg(s, index) + 1);
    flags_result(s, op[3].insn, reg(s, op[1].insn & 31u));
    TAIL g_bcond(s, op + 4, pc + 16);
}

// Fuse the back edge as well as the two LDRBs. Never read across a
// protection granule or a window boundary. Publish the first byte before
// even resolving the second address, which can fault in the chunk table.
GADGET(g_string_run) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned a = (op->insn >> 5) & 31u, b = (op[1].insn >> 5) & 31u;
    unsigned x = op->insn & 31u, y = op[1].insn & 31u;
    unsigned index = op->arg ? (op->insn >> 16) & 31u : 31;
    AArch64ThreadedRegs *t = &s->threaded;
    uint64_t left = reg(s, a) + reg(s, index), right = reg(s, b) + reg(s, index);
    const unsigned page = 1u << GUEST_WINDOW_PAGE_SHIFT;
    size_t l = page - (left & (page - 1)), r = page - (right & (page - 1));
    size_t limit = (l < r ? l : r) & ~(size_t)15;
    // Each page must already have passed a scalar read. A first byte
    // on a new page, and the last partial group, use the original loads.
    if (!limit || l == page || r == page ||
        (u->window == AARCH64_WINDOW_CHUNKED && u->shift < GUEST_WINDOW_PAGE_SHIFT))
        TAIL g_byte_pair(s, op, pc);

    _Alignas(16) unsigned char pair[32];
    t->pc = pc;
    uintptr_t first = host_of(s, u, left, left);
    aarch64_threaded_read_q(first, pair, s);
    t->x[x] = pair[0];
    if (!op->arg) t->x[a] = left + 1;
    t->pc = pc + 4;
    uintptr_t second = host_of(s, u, right, right);
    // Order shared with threaded_exec.S. The indexed form advances only
    // the index. The post-indexed form advances both base registers.
    uint64_t *regs[] = {&t->x[x], &t->x[y], &t->x[op->arg ? index : a],
                        op->arg ? NULL : &t->x[b], &t->pc, &t->nzcv};
    unsigned stop = aarch64_threaded_compare_run(first, second, pair, limit, regs, &t->interrupt_pending, s);
    if (stop == 16) GO(pc);

    t->x[x] = pair[stop];
    t->x[y] = pair[16 + stop];
    if (op->arg) t->x[index] += stop + 1;
    else {
        t->x[a] += stop; // Already advanced once before the second load.
        t->x[b] += stop + 1;
    }
    // The post-indexed loop's CBZ skips CMP on a left NUL. Preserve
    // the equal flags set by the preceding pair (at least the first).
    if (op->arg || pair[stop]) flags_result(s, op[3].insn, pair[16 + stop]);
    if (op->arg) TAIL g_bcond(s, op + 4, pc + 16);
    TAIL op[5].gadget(s, op + 5, pc + 20);
}

// Keep first-byte mismatches cheap. Execute the first pair
// without setting up a vector frame, then enter the long loop on a match.
GADGET(g_string_compare) {
    const ThreadedUnit *u = unit_of(op, pc);
    unsigned a = (op->insn >> 5) & 31u, b = (op[1].insn >> 5) & 31u;
    unsigned x = op->insn & 31u, y = op[1].insn & 31u;
    unsigned index = op->arg ? (op->insn >> 16) & 31u : 31;
    uint64_t left = reg(s, a) + reg(s, index), right = reg(s, b) + reg(s, index);
    s->threaded.pc = pc;
    uint64_t lhs = aarch64_threaded_read8(host_of(s, u, left, left), s);
    s->threaded.x[x] = lhs;
    if (!op->arg) s->threaded.x[a] = left + 1;
    s->threaded.pc = pc + 4;
    uint64_t rhs = aarch64_threaded_read8(host_of(s, u, right, right), s);
    s->threaded.x[y] = rhs;
    if (op->arg) s->threaded.x[index]++;
    else s->threaded.x[b] = right + 1;
    if (!lhs || lhs != rhs) {
        if (op->arg || lhs) flags_result(s, op[3].insn, rhs);
        if (op->arg) TAIL g_bcond(s, op + 4, pc + 16);
        TAIL op[5].gadget(s, op + 5, pc + 20);
    }
    s->threaded.nzcv = 0x60000000u;
    if (atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed)) {
        s->threaded.pc = pc;
        return 0;
    }
    TAIL g_string_run(s, op, pc);
}

// Bound after translation under the engine lock, in unused constant-pool
// capacity. No guest byte is read until this instruction actually runs.
// Each slot belongs to one immutable operation, and holds at most one
// result. On an epoch mismatch it permanently takes the normal read path.
typedef struct {
    const _Atomic uint64_t *epoch;
    uint64_t expected;
    uint64_t value;
    _Atomic unsigned state;
} BoundRead;

enum { READ_EMPTY, READ_WRITING, READ_READY };

static inline uint64_t read_bound(State *s, const Op *op, uint64_t pc, uint64_t addr, unsigned width) {
    BoundRead *slot = op->arg ? (BoundRead *)((uintptr_t)op + op->arg) : NULL;
    if (slot && atomic_load_explicit(&slot->state, memory_order_acquire) == READ_READY) {
        if (atomic_load_explicit(slot->epoch, memory_order_acquire) == slot->expected) return slot->value;
        slot = NULL;
    }
    uintptr_t host = host_of(s, unit_of(op, pc), addr, addr);
    uint64_t value = width == 8 ? aarch64_threaded_read64(host, s) : aarch64_threaded_read32(host, s);
    // A racing reader can always use its own load. No waiting, and no
    // half-published slot if a guest access faults.
    unsigned empty = READ_EMPTY;
    if (slot && atomic_load_explicit(slot->epoch, memory_order_acquire) == slot->expected &&
        atomic_compare_exchange_strong_explicit(&slot->state, &empty, READ_WRITING,
                                                memory_order_relaxed, memory_order_relaxed)) {
        slot->value = value;
        atomic_store_explicit(&slot->state, READ_READY, memory_order_release);
    }
    return value;
}

static inline uint64_t literal_address(uint32_t insn, uint64_t pc) {
    return pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x7ffffu, 19) * 4);
}

GADGET(g_external_literal) {
    unsigned opc = op->insn >> 30;
    s->threaded.pc = pc;
    uint64_t value = read_bound(s, op, pc, literal_address(op->insn, pc), opc == 1 ? 8 : 4);
    if (opc == 2) value = (uint64_t)aarch64_sign_extend(value, 32);
    set_reg(s, op->insn & 31u, value);
    NEXT();
}

// ADRP X16; LDR X17,[X16,#off]; ADD X16,X16,#off; BR X17.
// A mutable GOT is read every time. Never consume a return-stack entry.
static inline uint64_t plt_destination(State *s, const Op *op, uint64_t pc) {
    uint64_t base = adr_value(op->insn, pc);
    uint64_t slot = base + ((op[2].insn >> 10) & 4095u);
    set_reg(s, 16, base);
    s->threaded.pc = pc + 4;
    uint64_t target = read_bound(s, op, pc, slot, 8);
    set_reg(s, 17, target);
    set_reg(s, 16, slot);
    return target;
}

GADGET(g_plt) {
    uint64_t target = plt_destination(s, op, pc);
    op += 3;
    pc += 12;
    GO(target);
}

// Enter a validated stub directly from BL. Link once in the caller's
// generation. Resolve BR relative to its own unit, even on a cache miss.
GADGET(g_bl) {
    link_call(s, op, pc);
    uint64_t target = pc + (uint64_t)(aarch64_sign_extend(op->insn & 0x03ffffffu, 26) * 4);
    const Op *entry = branch_target(s, op, pc, target, NULL);
    if (!entry) {
        s->threaded.pc = target;
        return 0;
    }
    if (entry->gadget != g_plt) TAIL entry->gadget(s, entry, target);
    uint64_t dest = plt_destination(s, entry, target);
    op = entry + 3;
    pc = target + 12;
    GO(dest);
}

// All scan loops preserve the original access width, even for an
// unaligned last load. Return to the guest branch at every page boundary.
void aarch64_threaded_zero_run(uintptr_t addr, size_t groups, uint64_t *index, void *mask, void *result,
                               uint64_t *found, const _Atomic int *pending, State *s);
GADGET(g_zero_run) {
    const ThreadedUnit *u = unit_of(op, pc);
    AArch64ThreadedRegs *t = &s->threaded;
    unsigned base = (op->insn >> 5) & 31u, index = (op->insn >> 16) & 31u;
    uint64_t addr = t->x[base] + t->x[index];
    size_t groups = loop_bytes(u, addr) / 16;
    t->pc = pc;
    aarch64_threaded_zero_run(host_of(s, u, t->x[base], addr), groups ? groups : 1, &t->x[index],
                              t->v[op->insn & 31u], t->v[op[3].insn & 31u], &t->x[op[4].insn & 31u],
                              &t->interrupt_pending, s);
    TAIL g_tbz(s, op + 5, pc + 20);
}

// Look for either a zero byte or a matching byte. Evaluate the guest
// arithmetic verbatim: the XOR pattern and shared addend are live inputs.
// Commit the complete iteration before another potentially faulting LDR.
GADGET(g_dual_scan) {
    const ThreadedUnit *u = unit_of(op, pc);
    AArch64ThreadedRegs *t = &s->threaded;
    unsigned base = (op->insn >> 5) & 31u, x = op->insn & 31u, y = op[1].insn & 31u;
    unsigned a = op[2].insn & 31u, b = op[3].insn & 31u;
    uint64_t key = reg(s, (op[1].insn >> 16) & 31u), bias = reg(s, (op[2].insn >> 16) & 31u);
    uint64_t addr = t->x[base];
    size_t groups = loop_bytes(u, addr) / 8;
    t->pc = pc;
    uintptr_t host = host_of(s, u, addr, addr);
    for (;;) {
        uint64_t word = aarch64_threaded_read64(host, s), diff = word ^ key;
        uint64_t sum = word + bias, other = diff + bias;
        uint64_t match = other & ~diff, bits = (sum & ~word) | match;
        t->x[a] = sum;
        t->x[b] = other;
        t->x[y] = match;
        t->x[x] = bits;
        uint64_t test = bits & UINT64_C(0x8080808080808080);
        t->nzcv = (test >> 63) << 31 | (uint64_t)(test == 0) << 30;
        if (test || groups <= 1 || atomic_load_explicit(&t->interrupt_pending, memory_order_relaxed)) break;
        --groups;
        host += 8;
        t->x[base] += 8;
    }
    // On a page boundary or interrupt the original ADD and B advance
    // the pointer and poll the back edge, just as for an unfused entry.
    TAIL g_bcond(s, op + 8, pc + 32);
}

// Register order shared with the word scanner in threaded_exec.S.
// SCAN_END has four loop instructions preceding the load, guaranteed by
// the same-unit bounds in specialize_scan_loop.
// The unbounded ADD/BIC form has no length or end registers.
enum { SCAN_ZERO, SCAN_END, SCAN_COUNT };
void aarch64_threaded_word_run(uintptr_t addr, size_t groups, uint64_t *const regs[7], uint64_t bias,
                               uint64_t pattern, unsigned mode, const _Atomic int *pending, State *s);
GADGET(g_word_run) {
    const ThreadedUnit *u = unit_of(op, pc);
    AArch64ThreadedRegs *t = &s->threaded;
    unsigned mode = op->arg, base = (op->insn >> 5) & 31u, x = op->insn & 31u;
    unsigned add = mode == SCAN_ZERO ? 1 : 2;
    unsigned n = mode == SCAN_COUNT ? op[6].insn & 31u : mode == SCAN_END ? op[-3].insn & 31u : 31;
    unsigned extra = mode == SCAN_COUNT ? (op[4].insn >> 5) & 31u :
                     mode == SCAN_END ? (op[-3].insn >> 5) & 31u : 31;
    unsigned end = mode == SCAN_END ? (op[-2].insn >> 16) & 31u : 31;
    unsigned bias = (op[add].insn >> (mode == SCAN_COUNT ? 5 : 16)) & 31u;
    unsigned key = mode == SCAN_ZERO ? 31 : (op[1].insn >> (mode == SCAN_COUNT ? 16 : 5)) & 31u;
    uint64_t addr = t->x[base];
    size_t groups = loop_bytes(u, addr) / 8;
    if (mode != SCAN_ZERO) {
        uint64_t available = mode == SCAN_COUNT ? t->x[n] : t->x[end] - addr;
        if (groups > available / 8) groups = available / 8;
    }
    uint64_t *regs[] = {&t->x[base], &t->x[x], &t->x[op[add].insn & 31u], &t->nzcv,
                        &t->x[n], &t->x[extra], &t->x[end]};
    t->pc = pc;
    aarch64_threaded_word_run(host_of(s, u, addr, addr), groups ? groups : 1, regs, t->x[bias],
                              t->x[key], mode, &t->interrupt_pending, s);
    unsigned branch = add + 3;
    TAIL g_bcond(s, op + branch, pc + branch * 4);
}

// Two counted comparison loops. One subtracts the bytes and breaks
// before advancing on a mismatch. The other decrements the count between
// loads, then advances both bases even for the mismatching pair.
unsigned aarch64_threaded_counted(uintptr_t first, uintptr_t second, uint64_t *const regs[7],
                                  size_t bytes, unsigned subtract, unsigned char *pair,
                                  const _Atomic int *pending, State *s);
GADGET(g_counted_run) {
    unsigned sub = op->arg;
    unsigned i = sub ? 0 : 1, j = sub ? 1 : 3;
    unsigned a = (op[i].insn >> 5) & 31u, b = (op[j].insn >> 5) & 31u;
    unsigned x = op[i].insn & 31u, y = op[j].insn & 31u, n = op[sub ? 4 : 0].insn & 31u;
    AArch64ThreadedRegs *t = &s->threaded;
    if (!sub && !t->x[n]) TAIL g_cbz(s, op, pc);
    const ThreadedUnit *u = unit_of(op, pc);
    uint64_t left = t->x[a], right = t->x[b];
    t->pc = pc + i * 4;
    uintptr_t first = host_of(s, u, left, left);
    t->x[x] = aarch64_threaded_read8(first, s);
    if (!sub) --t->x[n];
    t->pc = pc + j * 4;
    uintptr_t second = host_of(s, u, right, right);
    t->x[y] = aarch64_threaded_read8(second, s);
    if (sub) {
        flags_result(s, op[2].insn, t->x[y]);
        if (t->x[x]) TAIL g_bcond(s, op + 3, pc + 12);
        flags_result(s, op[4].insn, 1);
    } else flags_result(s, op[6].insn, t->x[y]);
    ++t->x[a];
    ++t->x[b];
    // Only widen after both scalar reads succeeded. A zero byte is data.
    if (t->x[n] >= 8 && (sub || t->x[x] == t->x[y]) &&
        !atomic_load_explicit(&t->interrupt_pending, memory_order_relaxed)) {
        size_t span = common_bytes(u, left, right);
        if (span > 8) {
            size_t bytes = (t->x[n] < span - 1 ? t->x[n] : span - 1) & ~(size_t)7;
            uint64_t *regs[] = {&t->x[a], &t->x[b], &t->x[n], &t->x[x], &t->x[y], &t->pc, &t->nzcv};
            _Alignas(16) unsigned char pair[32];
            unsigned k = aarch64_threaded_counted(first + 1, second + 1, regs, bytes, sub, pair,
                                                  &t->interrupt_pending, s);
            if (k < 16) {
                t->x[x] = pair[k];
                t->x[y] = pair[16 + k];
                t->x[a] += k + !sub;
                t->x[b] += k + !sub;
                t->x[n] -= k; // The second form has already decremented once.
                flags_result(s, op[sub ? 2 : 6].insn, t->x[y]);
                if (sub) TAIL g_bcond(s, op + 3, pc + 12);
            }
        }
    }
    TAIL g_bcond(s, op + 7, pc + 28);
}

// STP/LDP x29,x30 with SP as the base. Fold an adjacent frame setup or
// stack release only after the pair succeeds. The guest address of SP can
// differ from the host pointer held in threaded.sp.
GADGET(g_frame_pair) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    AArch64ThreadedRegs *t = &s->threaded;
    t->pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), op->insn, WINDOW_PAIR, 0, &a);
    int load = (op->insn >> 22) & 1u;
    if (load) aarch64_threaded_pop_frame(a.host, &t->x[29], s);
    else aarch64_threaded_push_frame(a.host, &t->x[29], s);
    write_back(s, op->insn, &a);
    if (op->arg) {
        uint64_t bytes = op->arg - 1;
        if (load) t->sp += bytes;
        else t->x[29] = guest_sp(s) + bytes;
        ++op;
        pc += 4;
    }
    NEXT();
}

// Keep one guest destination in a host temporary for up to eight consecutive
// non-faulting integer operations. Other inputs remain in the register file.
// No guest flags, SP, memory or control flow inside the run.
static int simple_alu(uint32_t insn) {
    switch (insn & 0x7fe0fc00u) {
    case 0x0b000000u: case 0x4b000000u: // ADD, SUB
    case 0x0a000000u: case 0x2a000000u: case 0x4a000000u: // AND, ORR (including MOV), EOR
        return (insn & 31u) != 31;
    default: return 0;
    }
}

// Rotate the low W or X register, never the high half of an X input
// for a W operation. EXTR with unequal inputs stays in the library.
GADGET(g_rotate) {
    uint32_t insn = op->insn;
    unsigned shift = op->arg & 63u;
    uint64_t src = reg(s, (insn >> 16) & 31u);
    uint64_t value = insn >> 31 ? __builtin_rotateright64(src, shift)
                                : __builtin_rotateright32((uint32_t)src, shift);
    if (op->arg & 64u) value ^= reg(s, (insn >> 5) & 31u); // EOR with ROR
    set_reg_sf(s, insn & 31u, value, insn >> 31);
    NEXT();
}

GADGET(g_bic) {
    uint32_t insn = op->insn;
    uint64_t value = reg(s, (insn >> 5) & 31u) & ~reg(s, (insn >> 16) & 31u);
    set_reg_sf(s, insn & 31u, value, insn >> 31);
    NEXT();
}

// ROR tmp, src, #a; EOR tmp, tmp, src, ROR #b; optionally
// EOR dst, tmp, src, LSR #c. Both src and tmp stay live until the
// last use. A distinct final destination must not discard tmp.
enum { ROTATE_XOR_LSR = 1u << 18 }; // above three six-bit shift amounts

GADGET(g_rotate_xor) {
    unsigned tmp = op->insn & 31u, sf = op->insn >> 31;
    uint64_t src = reg(s, (op->insn >> 16) & 31u);
    unsigned a = op->arg & 63u, b = (op->arg >> 6) & 63u;
    if (!sf) src = (uint32_t)src;
    uint64_t value = sf ? __builtin_rotateright64(src, a) ^ __builtin_rotateright64(src, b)
                        : __builtin_rotateright32((uint32_t)src, a) ^ __builtin_rotateright32((uint32_t)src, b);
    s->threaded.x[tmp] = value; // translation excluded ZR
    if (op->arg & ROTATE_XOR_LSR) {
        set_reg(s, op[2].insn & 31u, value ^ (src >> ((op->arg >> 12) & 63u)));
        TAIL op[3].gadget(s, op + 3, pc + 12);
    }
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// The three inputs of each group are independent of the preceding
// writes in that group. Across groups reload after committing all three.
GADGET(g_moves) {
    for (unsigned i = 0; i < op->arg; i += 3) {
        uint32_t a = op[i].insn, b = op[i + 1].insn, c = op[i + 2].insn;
        uint64_t x = reg(s, (a >> 16) & 31u);
        uint64_t y = reg(s, (b >> 16) & 31u);
        uint64_t z = reg(s, (c >> 16) & 31u);
        set_reg_sf(s, a & 31u, x, a >> 31);
        set_reg_sf(s, b & 31u, y, b >> 31);
        set_reg_sf(s, c & 31u, z, c >> 31);
    }
    const Op *next = op + op->arg;
    TAIL next->gadget(s, next, pc + op->arg * 4);
}

// A single move immediately before a direct transfer. Use the branch's
// own PC for link, target lookup and interrupt handling.
GADGET(g_move_jump) {
    uint32_t insn = op->insn;
    set_reg_sf(s, insn & 31u, reg(s, (insn >> 16) & 31u), insn >> 31);
    if (op->arg) TAIL g_bl(s, op + 1, pc + 4);
    TAIL g_b(s, op + 1, pc + 4);
}

// MOV followed by a local arithmetic test and branch. Either input of
// the test may be the value just moved. The test can overwrite it too.
GADGET(g_move_test) {
    uint32_t insn = op->insn;
    set_reg_sf(s, insn & 31u, reg(s, (insn >> 16) & 31u), insn >> 31);
    uint64_t rhs = op->arg ? reg(s, op[1].arg) : op[1].arg;
    flags_result(s, op[1].insn, rhs);
    FINISH_LOCAL(2);
}

GADGET(g_alu_run) {
    unsigned rd = op->insn & 31u;
    uint64_t value = reg(s, (op->insn >> 5) & 31u);
    for (unsigned i = 0; i < op->arg; ++i) {
        uint32_t insn = op[i].insn;
        unsigned rm = (insn >> 16) & 31u;
        uint64_t rhs = i && rm == rd ? value : reg(s, rm);
        switch (insn & 0x7f000000u) {
        case 0x0b000000u: value += rhs; break;
        case 0x4b000000u: value -= rhs; break;
        case 0x0a000000u: value &= rhs; break;
        case 0x2a000000u: value |= rhs; break;
        default: value ^= rhs; break;
        }
        if (!(insn >> 31)) value = (uint32_t)value;
    }
    set_reg(s, rd, value);
    const Op *next = op + op->arg;
    TAIL next->gadget(s, next, pc + op->arg * 4);
}

// An extended run always reads its destination as Rn, so the next run
// may consume the live value without reading the thread state. No helper
// in the run can fault, change NZCV or enter the kernel.
static int accumulator_step(const Op *op, unsigned rd) {
    uint32_t insn = op->insn;
    if ((insn & 1023u) != (rd << 5 | rd)) return 0;
    if (op->gadget == g_add_immediate) return !(insn & (1u << 29));
    if (op->gadget != g_exec) return 0;
    return simple_alu(insn) || (insn & 0xffe00000u) == 0xca400000u || // EOR Xd,Xd,Xm,LSR
           (insn & 0x7fe0fc00u) == 0x1b007c00u; // MUL W/X
}

static inline uint64_t accumulate(const State *s, uint32_t insn, unsigned rd, uint64_t value) {
    if ((insn & 0x1f000000u) == 0x11000000u) { // ADD/SUB immediate
        uint64_t imm = ((insn >> 10) & 4095u) << ((insn >> 22) & 1u ? 12 : 0);
        value = insn & (1u << 30) ? value - imm : value + imm;
    } else {
        unsigned rm = (insn >> 16) & 31u;
        uint64_t rhs = rm == rd ? value : reg(s, rm);
        switch (insn & 0x7f000000u) {
        case 0x0b000000u: value += rhs; break;
        case 0x4b000000u: value -= rhs; break;
        case 0x0a000000u: value &= rhs; break;
        case 0x2a000000u: value |= rhs; break;
        case 0x1b000000u: value *= rhs; break;
        default: value ^= rhs >> ((insn >> 10) & 63u); break;
        }
    }
    return insn >> 31 ? value : (uint32_t)value;
}

// Register operations in short blocks. Keep exact W/X truncation and
// materialize flags even when the next branch only inspects one bit.
GADGET(g_register_flags) {
    uint32_t insn = op->insn;
    uint64_t rhs = reg(s, (insn >> 16) & 31u);
    if (insn & (1u << 24)) flags_result(s, insn, rhs);
    else {
        uint64_t bits = reg(s, (insn >> 5) & 31u) & rhs;
        if (!(insn >> 31)) bits = (uint32_t)bits;
        s->threaded.nzcv = (bits >> (insn >> 31 ? 63 : 31)) << 31 | (uint64_t)(bits == 0) << 30;
        set_reg(s, insn & 31u, bits);
    }
    NEXT();
}

static inline uint64_t product(const State *s, uint32_t insn) {
    uint64_t a = reg(s, (insn >> 5) & 31u), b = reg(s, (insn >> 16) & 31u);
    uint64_t v = a * b + reg(s, (insn >> 10) & 31u);
    return insn >> 31 ? v : (uint32_t)v;
}

GADGET(g_product) {
    set_reg(s, op->insn & 31u, product(s, op->insn));
    NEXT();
}

// RBIT feeding CLZ. A separate reverse destination stays live, including
// when CLZ sees zero (the architectural result is the operand width).
GADGET(g_reverse_count) {
    uint32_t insn = op->insn;
    uint64_t src = reg(s, (insn >> 5) & 31u);
    uint64_t rev = insn >> 31 ? __builtin_bitreverse64(src) : __builtin_bitreverse32((uint32_t)src);
    unsigned zeros = rev ? (unsigned)__builtin_clzll(rev) : 64u;
    set_reg(s, insn & 31u, rev);
    set_reg(s, op[1].insn & 31u, insn >> 31 ? zeros : zeros - 32u);
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

GADGET(g_variable_shift) {
    uint32_t insn = op->insn;
    uint64_t v = reg(s, (insn >> 5) & 31u);
    unsigned count = (unsigned)reg(s, (insn >> 16) & 31u) & (insn >> 31 ? 63u : 31u);
    if (!(insn >> 31)) v = (uint32_t)v;
    set_reg_sf(s, insn & 31u, insn & (1u << 10) ? v >> count : v << count, insn >> 31);
    NEXT();
}

static inline unsigned finish_test(State *s, const Op *op, unsigned rd, uint64_t value) {
    unsigned skip = 2;
    set_reg(s, rd, value);
    if (op[1].gadget == g_add_immediate) {
        uint32_t update = op[1].insn;
        unsigned src = (update >> 5) & 31u;
        set_reg(s, update & 31u, accumulate(s, update, src, src == rd ? value : reg(s, src)));
        ++op;
        ++skip;
    }
    uint32_t cmp = op[1].insn;
    uint64_t rhs = op[1].arg;
    if (op[1].gadget == g_local_compare) rhs = rhs == rd ? value : reg(s, (unsigned)rhs);
    uint64_t result = flagged_arithmetic(value, rhs, (cmp >> 30) & 1u, cmp >> 31, &s->threaded.nzcv);
    set_reg(s, cmp & 31u, result);
    return skip;
}

// A short register-only block ending in a local flags branch. The
// comparison reads the producer's result directly. A separate update
// between them may use that result, but may not overwrite it.
GADGET(g_flow_test) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u, rn = (insn >> 5) & 31u;
    uint64_t value = reg(s, rn);
    if ((insn & 0x7f800000u) == 0x12000000u) {
        value &= pool_of(unit_of(op, pc))[op->arg];
        if (!(insn >> 31)) value = (uint32_t)value;
    } else if ((insn & 0x7f000000u) == 0x1b000000u) {
        value = product(s, insn);
    } else {
        value = accumulate(s, insn, rn, value);
    }
    unsigned skip = finish_test(s, op, rd, value);
    FINISH_LOCAL(skip);
}

// ADD/SUB and CMP followed on fallthrough by an AND test. Carry the
// source (or the new result) across the edge. Only the taken path sees
// the first destination and NZCV, both dead on fallthrough.
GADGET(g_test_pair) {
    unsigned rd = op->insn & 31u, rn = (op->insn >> 5) & 31u;
    uint64_t src = reg(s, rn), value = accumulate(s, op->insn, rn, src);
    uint64_t flags;
    flagged_arithmetic(value, op[1].arg, 1, op[1].insn >> 31, &flags);
    if (op[2].arg & (1u << ((flags >> 28) & 15u))) {
        set_reg(s, rd, value);
        s->threaded.nzcv = flags;
        FINISH_LOCAL(2);
    }
    op += 3;
    pc += 12;
    if (((op->insn >> 5) & 31u) == rd) src = value;
    value = src & pool_of(unit_of(op, pc))[op->arg];
    if (!(op->insn >> 31)) value = (uint32_t)value;
    unsigned skip = finish_test(s, op, rd, value);
    FINISH_LOCAL(skip);
}

#undef FINISH_LOCAL

// The load is still observable. Publish its PC and keep the old Rt until
// the access succeeds. Only the non-faulting consumer commits a result.
GADGET(g_load_adjust) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), op->insn, (WindowForm)op->arg, 0, &a);
    uint64_t value = scalar_read(s, op->insn >> 30, a.host);
    uint32_t insn = op[1].insn;
    set_reg(s, insn & 31u, accumulate(s, insn, op->insn & 31u, value));
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// A pointer load immediately supplies the base of a second load.
// Publish the pointer before translating the second address, even when
// both loads write the same register. Never reuse the first page bias.
GADGET(g_load_indirect) {
    uint32_t load = op->insn, next = op[1].insn;
    if (misaligned_sp(s, load)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    const ThreadedUnit *unit = unit_of(op, pc);
    Access a;
    s->threaded.pc = pc;
    access_of(s, unit, load, (WindowForm)op->arg, 0, &a);
    uint64_t base = aarch64_threaded_read64(a.host, s);
    set_reg(s, load & 31u, base);
    s->threaded.pc = pc + 4;
    uintptr_t host = host_of(s, unit, base, base + scalar_offset(next));
    set_reg(s, next & 31u, scalar_read(s, next >> 30, host));
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// Retain the base across a bit test and a fallthrough load. Publish
// the first result before the branch, and never speculate the second read.
GADGET(g_guarded_load) {
    uint64_t base;
    if (op->arg) {
        base = reg(s, (op->insn >> 16) & 31u);
        set_reg(s, op->insn & 31u, base);
        ++op;
        pc += 4;
    } else {
        base = reg(s, (op->insn >> 5) & 31u);
    }
    uint32_t first = op->insn, test = op[1].insn, last = op[2].insn;
    const ThreadedUnit *u = unit_of(op, pc);
    s->threaded.pc = pc;
    uint64_t value = scalar_read(s, first >> 30, host_of(s, u, base, base + scalar_offset(first)));
    set_reg(s, first & 31u, value);
    unsigned bit = (test >> 31) << 5 | ((test >> 19) & 31u);
    if (((value >> bit) & 1u) == ((test >> 24) & 1u)) {
        ++op;
        pc += 4;
        GO(pc + (uint64_t)(aarch64_sign_extend((test >> 5) & 0x3fffu, 14) * 4));
    }
    s->threaded.pc = pc + 8;
    scalar_access(s, last, host_of(s, u, base, base + scalar_offset(last)));
    TAIL op[3].gadget(s, op + 3, pc + 12);
}

// Feed a loaded word to a bit or zero test, optionally shifting it
// first. Preserve the original branch entry and back-edge checks.
GADGET(g_load_test) {
    uint32_t load = op->insn;
    if (misaligned_sp(s, load)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), load, (WindowForm)op->arg, 0, &a);
    unsigned rt = load & 31u;
    uint64_t value = scalar_read(s, load >> 30, a.host);
    if (op[1].gadget == g_cbz) {
        set_reg(s, rt, value);
        TAIL g_cbz(s, op + 1, pc + 4);
    }
    if (op[1].gadget != g_tbz) {
        uint32_t shift = op[1].insn;
        unsigned rm = (shift >> 16) & 31u;
        unsigned count = (unsigned)(rm == rt ? value : reg(s, rm));
        value = shift >> 31 ? value >> (count & 63u) : (uint32_t)value >> (count & 31u);
        ++op;
        pc += 4;
    }
    set_reg(s, rt, value);
    TAIL g_tbz(s, op + 1, pc + 4);
}

// LDR; ADD/SUB; STR with identical unsigned-offset operands. Retain
// both memory operations (not atomic), and commit Rt before a store
// fault. No cached address escapes this operation.
GADGET(g_load_adjust_store) {
    if (misaligned_sp(s, op->insn)) return trap_out(s, pc, FN_TRAP_SP_ALIGNMENT);
    s->threaded.pc = pc;
    Access a;
    access_of(s, unit_of(op, pc), op->insn, WINDOW_UNSIGNED, 0, &a);
    unsigned rt = op->insn & 31u;
    uint64_t value = scalar_read(s, op->insn >> 30, a.host);
    set_reg(s, rt, accumulate(s, op[1].insn, rt, value));
    s->threaded.pc = pc + 8;
    scalar_access(s, op[2].insn, a.host);
    TAIL op[3].gadget(s, op + 3, pc + 12);
}

// Advance a pointer, publish it and load from the original pointer.
// Each access uses its own window translation, in program order, even
// if the store aliases the load. A fault observes every earlier result.
GADGET(g_adjust_store_load) {
    uint32_t add = op->insn, store = op[1].insn, load = op[2].insn;
    unsigned rn = (add >> 5) & 31u;
    set_reg(s, add & 31u, accumulate(s, add, rn, reg(s, rn)));
    if (misaligned_sp(s, store)) return trap_out(s, pc + 4, FN_TRAP_SP_ALIGNMENT);
    const ThreadedUnit *unit = unit_of(op, pc);
    Access a;
    s->threaded.pc = pc + 4;
    access_of(s, unit, store, WINDOW_UNSIGNED, 0, &a);
    scalar_access(s, store, a.host);
    s->threaded.pc = pc + 8;
    access_of(s, unit, load, WINDOW_UNSIGNED, 0, &a);
    scalar_access(s, load, a.host);
    TAIL op[3].gadget(s, op + 3, pc + 12);
}

GADGET(g_bic_xor) {
    uint32_t insn = op->insn, next = op[1].insn;
    unsigned tmp = insn & 31u, rm = (next >> 16) & 31u;
    uint64_t value = reg(s, (insn >> 5) & 31u) & ~reg(s, (insn >> 16) & 31u);
    if (!(insn >> 31)) value = (uint32_t)value;
    set_reg_sf(s, next & 31u, value ^ (rm == tmp ? value : reg(s, rm)), next >> 31);
    TAIL op[2].gadget(s, op + 2, pc + 8);
}

// Following B across basic blocks is experimental. With a limit of one
// the compiler removes the branch traversal and spills at the block end.
#ifdef VMIA_THREADED_CROSS_BLOCK
enum { ACCUMULATOR_BLOCK_LIMIT = 8 };
#else
enum { ACCUMULATOR_BLOCK_LIMIT = 1 };
#endif

// Follow only a direct B. Outside the unit, published_target checks the
// publication and updates the current generation. On a hit we must
// continue at that target even if it cannot consume the live value.
GADGET(g_accumulator) {
    unsigned rd = op->insn & 31u;
    uint64_t value = reg(s, rd);
    for (unsigned blocks = 1;; ++blocks) {
        unsigned count = op->arg;
        for (unsigned i = 0; i < count; ++i) value = accumulate(s, op[i].insn, rd, value);
        op += count;
        pc += count * 4;
        if (blocks == ACCUMULATOR_BLOCK_LIMIT || op->gadget != g_b ||
            atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed) ||
            atomic_load_explicit(&s->shadow_reentry, memory_order_relaxed) || s->sync_hi) break;
        uint64_t target = pc + (uint64_t)(aarch64_sign_extend(op->insn & 0x03ffffffu, 26) * 4);
        const Op *at = ((pc ^ target) >> FN_CODE_SHIFT) ? published_target(s, target, NULL)
                                                        : op + ((int64_t)(target - pc) >> 2);
        if (!at) break;
        op = at;
        pc = target;
        if (op->gadget != g_accumulator || (op->insn & 31u) != rd) break;
    }
    set_reg(s, rd, value);
    TAIL op->gadget(s, op, pc);
}

// LDR literal (arg: the member of m1g or m1v that loads it, as MEM_ARG).
static __attribute__((noinline)) void load_literal(State *s, const Op *op, uint64_t pc) {
    uint64_t ea = literal_address(op->insn, pc);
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

// LDAR changes no flags and needs only the address and a result. Keep the
// guest access in the fault-aware library, without a general register frame.
static uint64_t load_acquire(State *s, unsigned size, uintptr_t host) {
    switch (size) {
    case 0: return aarch64_threaded_load8(host, s);
    case 1: return aarch64_threaded_load16(host, s);
    case 2: return aarch64_threaded_load32(host, s);
    default: return aarch64_threaded_load64(host, s);
    }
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

// One attempt of LDXR/LDAXR, ADD/SUB immediate, STXR/STLXR. Leave the
// retry branch to its normal gadget so a contended loop still takes kicks.
// The load and store remain separate fault sites. On a store fault the guest
// must see the arithmetic result and the PC of STXR, not that of the load.
GADGET(g_exclusive_add) {
    unsigned size = op->insn >> 30, rt = op->insn & 31u, rn = (op->insn >> 5) & 31u;
    unsigned rd = op[1].insn & 31u, status = (op[2].insn >> 16) & 31u;
    AArch64ThreadedRegs *t = &s->threaded;
    t->pc = pc;
    uint64_t base = reg(s, rn);
    uintptr_t host = host_of(s, unit_of(op, pc), base, base);
    uint64_t old = load_acquire(s, size, host);
    uint64_t value = old + (uint64_t)(int64_t)(int32_t)op->arg;
    set_reg(s, rt, old);
    set_reg_sf(s, rd, value, size == 3);
    t->monitor = host;
    t->monitor_size = 1u << size;
    t->monitor_value[0] = old;
    t->monitor_value[1] = 0;
    t->pc = pc + 8;
    uint64_t got = cas(s, size, host, old, value & ones(8u << size));
    t->monitor = 0;
    set_reg(s, status, got != old);
    TAIL op[3].gadget(s, op + 3, pc + 12);
}

// Replace only the first entry. Branches into ADD or STXR still execute the
// original instructions. Exclude SP, flags, pairs and writes to the address.
static void specialize_exclusive_add(Op *op) {
    if (op->gadget != g_exclusive || op[1].gadget != g_add_immediate || op[2].gadget != g_exclusive) return;
    uint32_t load = op->insn, add = op[1].insn, store = op[2].insn;
    if ((load & 0x3fff7c00u) != 0x085f7c00u || (store & 0x3fe07c00u) != 0x08007c00u) return;
    unsigned size = load >> 30, rn = (load >> 5) & 31u, rt = load & 31u, rd = add & 31u;
    unsigned status = (store >> 16) & 31u;
    if (rn == 31 || rt == 31 || rd == 31 || rn == rt || rn == rd || status == rn || status == rd) return;
    if ((add >> 31) != (size == 3) || (add & (1u << 29)) || ((add >> 5) & 31u) != rt) return;
    if ((store >> 30) != size || ((store >> 5) & 31u) != rn || (store & 31u) != rd) return;
    uint32_t imm = ((add >> 10) & 0xfffu) << ((add >> 22) & 1u ? 12 : 0);
    op->arg = (add & (1u << 30)) ? 0u - imm : imm;
    op->gadget = g_exclusive_add;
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
            if (((insn >> 29) & 3u) == 3 || sf != n || (!sf && (immr >= 32 || imms >= 32)))
                return unsupported(op);
            unsigned pos = immr > imms ? (sf ? 64 : 32) - immr : 0;
            unsigned length = imms + 1 - (pos ? 0 : immr);
            return set_op(op, g_bitfield, (63 - imms) | ((64 - length) << 6) | (pos << 12));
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
            uint64_t wmask;
            if ((!sf && (insn >> 22 & 1u)) ||
                logical_mask((insn >> 22) & 1u, (insn >> 10) & 63u, (insn >> 16) & 63u, sf ? 64 : 32, &wmask))
                return;
            pool[*pool_count] = wmask;
            return set_op(op, g_logical_immediate, (*pool_count)++);
        }
        if ((insn & 0x1f800000u) == 0x11000000u) return set_op(op, g_add_immediate, 0);
        if ((insn >> 22 & 3u) || ((insn >> 10) & 7u) > 4) return; // extended register: shift > 4 does not exist
        if ((insn & 0xffe06000u) == 0x8b204000u && rn != 31 && rd != 31)
            return set_op(op, g_add_word, (insn >> 10) & 7u);
        return set_op(op, g_add_extended, family_index(FAM_addext, insn) << 8 | FAM_addext);
    }
    case AARCH64_DECODED_ADR: return set_op(op, g_adr, 0);
    case AARCH64_DECODED_B: return set_op(op, g_b, 0);
    case AARCH64_DECODED_BL: return set_op(op, g_bl, 0);
    case AARCH64_DECODED_BCOND: return set_op(op, g_bcond, 0);
    case AARCH64_DECODED_CBZ: return set_op(op, g_cbz, 0);
    case AARCH64_DECODED_TBZ: return set_op(op, g_tbz, 0);
    case AARCH64_DECODED_BR: return set_op(op, g_branch_register, 0);
    case AARCH64_DECODED_RET: return set_op(op, g_ret, 0);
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
        // Use only the snapshot already copied under the engine lock. The
        // source digest and invalidation then cover both load and data.
        uint64_t off = d->address - req->guest_page;
        unsigned bytes = opc == 1 ? 8 : 4;
        if (!vec && req->fold_literals && req->immutable && !req->single_step && !req->breakpoint_count &&
            off <= FN_CODE_SIZE - bytes && !(off & (bytes - 1))) {
            uint64_t value = 0;
            memcpy(&value, (const unsigned char *)req->source + off, bytes);
            if (opc == 2) value = (uint64_t)aarch64_sign_extend(value, 32);
            pool[*pool_count] = value;
            return set_op(op, g_constant, (*pool_count)++);
        }
        static const uint8_t general[3] = {2 | 1 << 2, 3 | 1 << 2, 2 | 2 << 2}, simd[3] = {2 | 1 << 2, 3 | 1 << 2, 0 | 3 << 2};
        return set_op(op, g_literal, MEM_ARG(vec ? FAM_m1v : FAM_m1g, 0, vec ? simd[opc] : general[opc]));
    }
    case AARCH64_DECODED_MEM: return build_load_store(op, d, req);
    case AARCH64_DECODED_SVE_SME: return;
    }
}

static int plain_scalar(const Op *op, WindowForm form) {
    return op->gadget == g_load_store && (op->arg & 255u) == FAM_m1g &&
           ((op->arg >> 8) & 7u) == (unsigned)form && !(op->insn & (1u << 23));
}

// No register written by one iteration may alias another loop operand.
static int distinct5(unsigned a, unsigned b, unsigned x, unsigned y, unsigned n) {
    return a != 31 && b != 31 && x != 31 && y != 31 && n != 31 &&
           a != b && a != x && a != y && a != n && b != x && b != y && b != n &&
           x != y && x != n && y != n;
}

static int byte_load(const Op *op) {
    return op->gadget == g_load_store && (op->insn & 0xfffffc00u) == 0x39400000u;
}

static void specialize_compare_bytes(Op *op) {
    if (op[7].gadget != g_bcond) return;
    int sub = op[7].insn == 0x54ffff21u;
    if (!sub && (op[7].insn != 0x54ffff20u || op->gadget != g_cbz || op->insn >> 24 != 0xb4u)) return;
    Op *first = op + (sub ? 0 : 1), *second = op + (sub ? 1 : 3);
    if (!byte_load(first) || !byte_load(second)) return;
    unsigned a = (first->insn >> 5) & 31u, b = (second->insn >> 5) & 31u;
    unsigned x = first->insn & 31u, y = second->insn & 31u, n = op[sub ? 4 : 0].insn & 31u;
    if (!distinct5(a, b, x, y, n)) return;
    unsigned step = sub ? 5 : 4;
    if (op[step].insn != (0x91000400u | a << 5 | a) ||
        op[step + 1].insn != (0x91000400u | b << 5 | b)) return;
    if (sub) {
        if (op[2].gadget != g_exec || op[2].insn != (0x6b000000u | y << 16 | x << 5 | x) ||
            op[3].gadget != g_bcond || (op[3].insn & 15u) != 1 ||
            op[4].insn != (0xf1000400u | n << 5 | n)) return;
    } else if (op[2].insn != (0xd1000400u | n << 5 | n) ||
               op[6].insn != (0x6b00001fu | y << 16 | x << 5)) return;
    set_op(op, g_counted_run, sub);
}

static int bulk_tail(const Op *op, unsigned base, uint32_t branch) {
    unsigned n = op->insn & 31u;
    return n != 31 && n != base && op->gadget == g_add_immediate &&
           op->insn == (0xf1010000u | n << 5 | n) && op[1].gadget == g_bcond && op[1].insn == branch;
}

// Match instruction semantics, not symbols. Keep the original memory
// argument for a split-window fallback and every interior entry intact.
static void specialize_bulk(Op *op, size_t left) {
    if (left < 2) return;
    uint32_t first = op->insn;
    unsigned d = first & 31u;
    if (op->gadget == g_add_immediate && left >= 4 && d != 31 &&
        first == (0x91010000u | d << 5 | d) && op[1].gadget == g_dc_zva &&
        op[1].insn == (0xd50b7420u | d) && bulk_tail(op + 2, d, 0x54ffffa8u))
        return set_op(op, g_zva_run, 0);
    if (op->gadget != g_load_store) return;
    unsigned base = (first >> 5) & 31u, rt = first & 31u;
    if (base == 31) return;
    if ((first & 0xfffffc00u) == 0x3cc10400u && left >= 4) {
        unsigned n = op[1].insn & 31u;
        if (n != 31 && op[1].gadget == g_add_immediate && op[1].insn == (0xf1000400u | n << 5 | n) &&
            op[2].gadget == g_load_store && (op[2].insn & 0xfffffc1fu) == (0x3c810400u | rt) &&
            ((op[2].insn >> 5) & 31u) != 31 && op[3].gadget == g_bcond && op[3].insn == 0x54ffffa1u)
            op->gadget = g_vector_copy;
        return;
    }
    if (first == (0xad010000u | rt << 10 | base << 5 | rt) && op[1].gadget == g_load_store &&
        op[1].insn == (0xad820000u | rt << 10 | base << 5 | rt)) {
        op->gadget = left >= 4 && bulk_tail(op + 2, base, 0x54ffffa8u) ? g_fill_run : g_fill64;
        return;
    }

    // Alternating stores and loads at +16,+32,+48,+64. Only the final
    // pair updates each base. Neither base may alias the data registers.
    if (left < 8 || (first >> 15) != (0xa9010000u >> 15) || rt > 23) return;
    unsigned src = (op[1].insn >> 5) & 31u;
    if (src == 31 || src == base || src - rt < 8 || base - rt < 8) return;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned r = rt + 2 * i;
        uint32_t fields = (i == 3 ? 0xa9800000u : 0xa9000000u) | (i + 1) << 16 | (r + 1) << 10 | r;
        if (op[2 * i].gadget != g_load_store || op[2 * i].insn != (fields | base << 5) ||
            op[2 * i + 1].gadget != g_load_store || op[2 * i + 1].insn != (fields | 0x00400000u | src << 5))
            return;
    }
    op->gadget = g_copy_pairs;
    if (left >= 10 && bulk_tail(op + 8, base, 0x54fffee8u)) {
        unsigned n = op[8].insn & 31u;
        if (n != src && n - rt >= 8) op->gadget = g_pairs_run;
    }
}

// Both byte destinations, both bases and the optional loop counter
// must be independent. Keep the shorter pair gadget for all other loops.
static int string_operands(uint32_t first, uint32_t second, unsigned index) {
    unsigned a = (first >> 5) & 31u, b = (second >> 5) & 31u;
    unsigned x = first & 31u, y = second & 31u;
    return x != 31 && y != 31 && a != b && x != y && a != x && a != y && b != x && b != y &&
           index != x && index != y && index != a && index != b;
}

// Match the actual addressing and register flow. Keep helpers, traps and
// unsupported encodings on their original paths.
static void specialize_scan(Op *op, size_t left) {
    if (left < 2) return;
    uint32_t a = op->insn, b = op[1].insn;
    unsigned r = a & 31u, t = b & 31u;
    if (op->gadget == g_exec && (a & 0xfffffc00u) == 0x4e209800u && left >= 3 &&
        op[1].gadget == g_exec && b == (0x6e30a800u | r << 5 | t) &&
        op[2].gadget == g_exec && (op[2].insn & ~31u) == (0x1e260000u | t << 5))
        return set_op(op, g_vector_zero, 0);
    if (op->gadget == g_adr && left >= 4 && (a & 0x9f00001fu) == 0x90000010u &&
        op[1].gadget == g_load_store && (b & 0xffc003ffu) == 0xf9400211u &&
        op[2].gadget == g_add_immediate && (op[2].insn & 0xffc003ffu) == 0x91000210u &&
        ((op[2].insn >> 10) & 4095u) == (((b >> 10) & 4095u) << 3) &&
        op[3].gadget == g_branch_register && op[3].insn == 0xd61f0220u)
        return set_op(op, g_plt, 0);
    if (op->gadget != g_load_store || ((a >> 5) & 31u) == 31) return;
    if (op[1].gadget == g_load_store && ((b >> 5) & 31u) != 31) {
        if ((a & 0xfffffc00u) == 0x38401400u && (b & 0xfffffc00u) == 0x38401400u &&
            r != ((a >> 5) & 31u) && t != ((b >> 5) & 31u)) {
            if (left >= 5 && op[2].gadget == g_cbz && op[2].insn == (0x34000060u | r) &&
                op[3].gadget == g_exec && op[3].insn == (0x6b00001fu | t << 16 | r << 5) &&
                op[4].gadget == g_bcond && op[4].insn == 0x54ffff80u && string_operands(a, b, 31))
                return set_op(op, g_string_compare, 0);
            return set_op(op, g_byte_pair, 0);
        }
        unsigned index = (a >> 16) & 31u;
        if (left >= 5 && index != 31 && (a & 0xffe0fc00u) == 0x38606800u &&
            (b & 0xfffffc00u) == (a & 0xfffffc00u) && op[2].gadget == g_add_immediate &&
            op[2].insn == (0x91000400u | index << 5 | index) && op[3].gadget == g_exec &&
            op[3].insn == (0x6b00001fu | t << 16 | r << 5) && op[4].gadget == g_bcond) {
            if (left >= 6 && op[4].insn == 0x54000061u && op[5].gadget == g_cbz &&
                op[5].insn == (0x35ffff60u | t) && string_operands(a, b, index))
                return set_op(op, g_string_compare, 1);
            return set_op(op, g_byte_pair, 1);
        }
    }
    if (left < 4 || (a & 0xfffffc00u) != 0xf9400000u) return;
    unsigned i = (b & 0xffe0fc1fu) == (0xca000000u | r) ? 2 : 1;
    if (left < i + 3 || op[1].gadget != g_exec || op[i].gadget != g_exec || op[i + 1].gadget != g_exec) return;
    uint32_t add = op[i].insn, combine = op[i + 1].insn, test = op[i + 2].insn;
    unsigned tmp = add & 31u;
    if (((add & 0xffe0fc00u) == 0x8b000000u && combine == (0x8a200000u | r << 16 | tmp << 5 | r) &&
         op[i + 2].gadget == g_logical_immediate && test == (0xf201c01fu | r << 5)) ||
        ((add & 0xffe0fc00u) == 0xcb000000u && combine == (0xaa000000u | r << 16 | tmp << 5 | r) &&
         op[i + 2].gadget == g_exec && (test & ~0x3e0u) == (0xea20001fu | r << 16)))
        set_op(op, g_word_scan, i + 3);
}

// LDR, EOR, two ADD/BIC chains, ORR, TST, B.NE, ADD, B back to LDR.
// No write may clobber the key, bias, or another intermediate result.
static void specialize_dual_scan(Op *op) {
    unsigned base = (op->insn >> 5) & 31u, x = op->insn & 31u, y = op[1].insn & 31u;
    unsigned a = op[2].insn & 31u, b = op[3].insn & 31u;
    unsigned key = (op[1].insn >> 16) & 31u, bias = (op[2].insn >> 16) & 31u;
    if (!distinct5(base, x, y, a, b)) return;
    uint32_t writes = (1u << base) | (1u << x) | (1u << y) | (1u << a) | (1u << b);
    if (writes & ((1u << key) | (1u << bias))) return;
    for (unsigned i = 1; i <= 6; ++i) if (op[i].gadget != g_exec) return;
    if (op[1].insn == (0xca000000u | key << 16 | x << 5 | y) &&
        op[2].insn == (0x8b000000u | bias << 16 | x << 5 | a) &&
        op[3].insn == (0x8b000000u | bias << 16 | y << 5 | b) &&
        op[4].insn == (0x8a200000u | x << 16 | a << 5 | x) &&
        op[5].insn == (0x8a200000u | y << 16 | b << 5 | y) &&
        op[6].insn == (0xaa000000u | y << 16 | x << 5 | x) &&
        op[7].gadget == g_logical_immediate && op[7].insn == (0xf201c01fu | x << 5) &&
        op[8].gadget == g_bcond && (op[8].insn & 15u) == 1 &&
        op[9].gadget == g_add_immediate && op[9].insn == (0x91002000u | base << 5 | base) &&
        op[10].gadget == g_b && op[10].insn == 0x17fffff6u)
        set_op(op, g_dual_scan, 0);
}

// Recognize a complete back edge only after checking the shorter
// zero-test sequence. The constants are guest operands, not assumptions.
static void specialize_scan_loop(Op *op, size_t before, size_t left) {
    if (left < 5) return;
    uint32_t a = op->insn;
    unsigned base = (a >> 5) & 31u, x = a & 31u;
    if (op->gadget == g_load_store && left >= 6 && (a & 0xffe0fc00u) == 0x3ce06800u) {
        unsigned i = (a >> 16) & 31u, v = op[3].insn & 31u, out = op[4].insn & 31u;
        if (base != 31 && i != 31 && out != 31 && base != i && out != i && out != base && v != x &&
            op[1].insn == (0x91004000u | i << 5 | i) && op[2].gadget == g_exec &&
            op[2].insn == (0x4e209800u | x << 5 | x) && op[3].gadget == g_exec &&
            op[3].insn == (0x6e30a800u | x << 5 | v) && op[4].gadget == g_exec &&
            op[4].insn == (0x1e260000u | v << 5 | out) && op[5].gadget == g_tbz &&
            op[5].insn == (0x3607ff60u | out))
            set_op(op, g_zero_run, 0);
        return;
    }
    if (left >= 11 && op->gadget == g_load_store && (a & 0xfffffc00u) == 0xf9400000u &&
        op[10].insn == 0x17fffff6u) return specialize_dual_scan(op);
    if (op->gadget != g_word_scan) return;
    unsigned i = op->arg - 3, tmp = op[i].insn & 31u;
    if (x == 31 || tmp == 31 || base == x || base == tmp || x == tmp ||
        left <= i + 3 || op[i + 3].gadget != g_bcond) return;
    uint32_t writes = (1u << base) | (1u << x) | (1u << tmp);
    unsigned bias = (op[i].insn >> 16) & 31u;
    if ((op[i].insn & 0xffe0ffffu) == (0x8b000000u | x << 5 | tmp) && !(writes & (1u << bias))) {
        if (i == 1 && before && op[-1].insn == (0x91002000u | base << 5 | base) &&
            op[4].insn == 0x54ffff60u) return set_op(op, g_word_run, SCAN_ZERO);
        if (i != 2 || before < 4 || op[5].insn != 0x54fffee0u) return;
        unsigned n = op[-3].insn & 31u, end = (op[-2].insn >> 16) & 31u;
        unsigned hi = (op[-3].insn >> 5) & 31u, key = (op[1].insn >> 5) & 31u;
        if (n == 31 || (writes & (1u << n))) return;
        writes |= 1u << n;
        if (!(writes & ((1u << end) | (1u << hi) | (1u << bias) | (1u << key))) &&
            op[-4].insn == (0x91002000u | base << 5 | base) &&
            op[-3].insn == (0xcb000000u | base << 16 | hi << 5 | n) &&
            op[-2].insn == (0xeb00001fu | end << 16 | base << 5) &&
            (op[-1].insn & 0xff00001fu) == 0x54000000u &&
            op[1].insn == (0xca000000u | x << 16 | key << 5 | x))
            set_op(op, g_word_run, SCAN_END);
    } else if (i == 2 && left >= 10 && (op[5].insn & 15u) == 1 && op[9].insn == 0x54fffee8u) {
        unsigned n = op[6].insn & 31u, key = (op[1].insn >> 16) & 31u;
        unsigned mask = (op[4].insn >> 5) & 31u, sub = (op[2].insn >> 5) & 31u;
        if (n == 31 || (writes & (1u << n))) return;
        writes |= 1u << n;
        if (!(writes & ((1u << key) | (1u << mask) | (1u << sub))) &&
            op[1].insn == (0xca000000u | key << 16 | x << 5 | x) &&
            op[2].insn == (0xcb000000u | x << 16 | sub << 5 | tmp) &&
            op[6].insn == (0xd1002000u | n << 5 | n) && op[7].insn == (0x91002000u | base << 5 | base) &&
            op[8].insn == (0xf1001c1fu | n << 5)) set_op(op, g_word_run, SCAN_COUNT);
    }
}

// LDUR/STUR use a signed byte offset. Exclude writeback and
// unprivileged forms so the base and permissions stay unchanged.
static int plain_offset(const Op *op) {
    return plain_scalar(op, WINDOW_UNSIGNED) ||
           (plain_scalar(op, WINDOW_IMM9) && !(op->insn & 0xc00u));
}

static int integer_pair_op(uint32_t insn) {
    uint32_t pair = insn & 0xffc003e0u;
    return ((insn & 0xff800000u) == 0xa9000000u || pair == 0xa98003e0u || pair == 0xa8c003e0u) &&
           (!(insn & (1u << 22)) || (insn & 31u) != ((insn >> 10) & 31u));
}

static void specialize_memory(Op *op, size_t left) {
    if (op->gadget != g_load_store) return;
    if (integer_pair_op(op->insn)) {
        unsigned n = 1;
        if (((op->insn >> 5) & 31u) == 31) {
            while (n < left && n < 8 && op[n].gadget == g_load_store &&
                   ((op[n].insn >> 5) & 31u) == 31 && integer_pair_op(op[n].insn)) ++n;
        }
        return set_op(op, n > 1 ? g_stack_run : g_integer_pair, n);
    }
    if (plain_scalar(op, WINDOW_REGISTER)) return set_op(op, g_scalar, WINDOW_REGISTER);
    if (!plain_offset(op)) return;
    unsigned rn = (op->insn >> 5) & 31u, count = 1;
    while (count < left && count < 8 && plain_offset(op + count) &&
           ((op[count].insn >> 5) & 31u) == rn) {
        uint32_t prev = op[count - 1].insn;
        if (rn != 31 && (prev & (1u << 22)) && (prev & 31u) == rn) break;
        ++count;
    }
    if (count == 1) return set_op(op, g_scalar, (op->arg >> 8) & 7u);
    set_op(op, g_memory_run, count);
}

static void specialize_address(Op *op, size_t left) {
    if (left < 2) return;
    unsigned first = op->insn & 31u;
    if (op->gadget == g_adr && first != 31 && plain_offset(op + 1) && ((op[1].insn >> 5) & 31u) == first)
        return set_op(op, g_address_access, 0);
    // Nonnegative X-pair offset representable by the subsequent STR.
    uint32_t pair = op->insn;
    if (left < 7 || op->gadget != g_integer_pair || (pair & 0xffe00000u) != 0xa9400000u ||
        op[1].gadget != g_exec || op[2].gadget != g_exec || op[3].gadget != g_bcond ||
        (op[3].insn & 15u) || op[4].gadget != g_add_immediate ||
        !plain_scalar(op + 5, WINDOW_UNSIGNED) || !plain_offset(op + 6)) return;
    unsigned base = (pair >> 5) & 31u, second = (pair >> 10) & 31u;
    unsigned saved = op[1].insn & 31u, next = op[4].insn & 31u;
    if (base == 31 || first == 31 || second == 31 || saved == 31 || next == 31 ||
        base == first || base == second || saved == first || saved == second ||
        next == first || next == saved) return;
    if (op[1].insn == (0xaa0003e0u | base << 16 | saved) &&
        op[2].insn == (0xeb00001fu | second << 16 | first << 5) &&
        (op[4].insn & 0xffc003ffu) == (0x91000000u | first << 5 | next) &&
        op[5].insn == (0xf9000000u | ((pair >> 15) & 63u) << 10 | saved << 5 | next) &&
        (op[6].insn & 0x004003e0u) == (0x00400000u | first << 5))
        set_op(op, g_cursor_access, 0);
}

// Work forwards and change only the entry at w. Interior entry points
// retain their independent semantics, including branches into a run.
static void specialize_run(Op *op, size_t left) {
    uint32_t insn = op->insn;
    unsigned rd = insn & 31u;
    if (rd != 31 && accumulator_step(op, rd)) {
        unsigned n = 1;
        int extended = !simple_alu(insn);
        while (n < left && n < 16 && accumulator_step(&op[n], rd)) {
            extended |= !simple_alu(op[n].insn);
            ++n;
        }
        if ((n >= 2 && extended) || n > 8 || (n < left && op[n].gadget == g_b))
            return set_op(op, g_accumulator, n);
    }
    if (op->gadget == g_exec && simple_alu(insn)) {
        unsigned n = 1;
        while (n < left && n < 8 && op[n].gadget == g_exec && simple_alu(op[n].insn) &&
               (op[n].insn & 1023u) == (rd << 5 | rd)) ++n;
        return set_op(op, g_alu_run, n);
    }
    if (op->gadget == g_exec) {
        unsigned shift = (insn >> 10) & 63u, sf = insn >> 31;
        int ror = (insn & 0xffe00000u) == (sf ? 0x93c00000u : 0x13800000u) &&
                  ((insn >> 5) & 31u) == ((insn >> 16) & 31u);
        if ((sf || shift < 32) && (ror || (insn & 0x7fe00000u) == 0x4ac00000u))
            return set_op(op, g_rotate, ror ? shift : shift | 64u);
        if ((insn & 0x7fe0fc00u) == 0x0a200000u) return set_op(op, g_bic, 0);
        if ((insn & 0x7fe08000u) == 0x1b000000u) return set_op(op, g_product, 0);
        if ((insn & 0x7fe0f800u) == 0x1ac02000u) return set_op(op, g_variable_shift, 0);
        if (left >= 2 && rd != 31 && (insn & 0x7ffffc00u) == 0x5ac00000u &&
            op[1].gadget == g_exec && (op[1].insn & ~31u) == ((insn & 0x80000000u) | 0x5ac01000u | rd << 5))
            return set_op(op, g_reverse_count, 0);
        // Prefer the local CMP + branch path. For other unshifted
        // ADDS/SUBS and ANDS, register 31 denotes ZR in all positions.
        if (left >= 2 && (insn & 0x7fe0fc1fu) == 0x6b00001fu && op[1].gadget == g_bcond)
            return set_op(op, g_compare_branch, (insn >> 16) & 31u);
        if ((insn & 0x7fe0fc00u) == 0x6a000000u || (insn & 0x3fe0fc00u) == 0x2b000000u)
            return set_op(op, g_register_flags, 0);
    }
    if (left < 2) return;
    uint32_t next = op[1].insn;
    if (op->gadget == g_add_immediate && (insn & (1u << 29)) && ((insn >> 5) & 31u) != 31 &&
        op[1].gadget == g_bcond) {
        uint32_t imm = ((insn >> 10) & 4095u) << ((insn & (1u << 22)) ? 12 : 0);
        return set_op(op, g_flags_branch, imm);
    }
    int add64 = op[1].gadget == g_add_immediate && (next & 0xffc00000u) == 0x91000000u;
    if (op->gadget == g_adr && (insn >> 31) && add64 && (insn & 31u) != 31 &&
        ((next >> 5) & 31u) == (insn & 31u) && (next & 31u) != 31)
        return set_op(op, g_page_address, (next >> 10) & 4095u);
    if (op->gadget != g_load_store) return;
    uint32_t pair = insn & 0xffc07fffu;
    int save = pair == 0xa9807bfdu || pair == 0xa9007bfdu; // pre-index or offset
    int restore = pair == 0xa8c07bfdu || pair == 0xa9407bfdu; // post-index or offset
    if (save || restore) {
        int fold = add64 && (next & 1023u) == (save ? 0x3fdu : 0x3ffu);
        set_op(op, g_frame_pair, fold ? 1 + ((next >> 10) & 4095u) : 0);
    }
}

static int register_move(uint32_t insn) {
    return (insn & 0x7fe0ffe0u) == 0x2a0003e0u && (insn & 31u) != 31;
}

static void specialize_registers(Op *op, size_t left) {
    if (left < 2) return;
    uint32_t insn = op->insn;
    // Match only an unmodified ROR source and a same-width EOR chain.
    if (op->gadget == g_rotate && op->arg < 64 && op[1].gadget == g_exec) {
        unsigned tmp = insn & 31u, src = (insn >> 16) & 31u, sf = insn >> 31;
        uint32_t second = op[1].insn, base = sf << 31 | src << 16 | tmp << 5;
        if (tmp == 31 || tmp == src || (second & 0xffff03ffu) != (0x4ac00000u | base | tmp)) return;
        unsigned b = (second >> 10) & 63u;
        if (!sf && b >= 32) return;
        uint32_t arg = op->arg | (b << 6);
        if (left >= 3 && op[2].gadget == g_exec && (op[2].insn & 0xffff03e0u) == (0x4a400000u | base)) {
            unsigned c = (op[2].insn >> 10) & 63u;
            if (sf || c < 32) arg |= (c << 12) | ROTATE_XOR_LSR;
        }
        return set_op(op, g_rotate_xor, arg);
    }
    if (op->gadget != g_alu_run || op->arg != 1 || !register_move(insn)) return;
    if (op[1].gadget == g_b || op[1].gadget == g_bl)
        return set_op(op, g_move_jump, op[1].gadget == g_bl);
    // MOV saved,base; LDR field,[base]; TBZ/TBNZ field; LDR ...,[saved].
    // The first load may overwrite base, but cannot overwrite saved.
    unsigned base = (insn >> 16) & 31u, saved = insn & 31u;
    if (left >= 4 && insn >> 31 && base != 31 && plain_offset(op + 1) &&
        (op[1].insn & 0x4003e0u) == (0x400000u | base << 5) &&
        (op[1].insn & 31u) != saved && (op[1].insn & 31u) != 31 &&
        op[2].gadget == g_tbz && (op[2].insn & 31u) == (op[1].insn & 31u) &&
        plain_offset(op + 3) && (op[3].insn & 0x4003e0u) == (0x400000u | saved << 5))
        return set_op(op, g_guarded_load, 1);
    unsigned n = 0;
    uint32_t written = 0;
    // Two MOVs with a read-after-write dependency cannot be staged together.
    while (n < left && n < 9) {
        uint32_t move = op[n].insn;
        if (n && (op[n].gadget != g_exec || !register_move(move))) break;
        if (written & (1u << ((move >> 16) & 31u))) break;
        written |= 1u << (move & 31u);
        ++n;
        if (n % 3 == 0) written = 0;
    }
    if (n >= 3) set_op(op, g_moves, n - n % 3);
}

static int plain_adjust(const Op *op) {
    return op->gadget == g_add_immediate && !(op->insn & (1u << 29)) &&
           (op->insn & 31u) != 31 && ((op->insn >> 5) & 31u) != 31;
}

// Follow the tested register back to its nearest definition. Permit
// just one intervening non-faulting ADD/SUB, never a memory or flag use.
static void specialize_flow(Op *cmp, size_t before) {
    unsigned input = (cmp->insn >> 5) & 31u;
    if (!before || input == 31) return;
    Op *producer = cmp - 1;
    if ((producer->insn & 31u) != input) {
        if (before < 2 || !plain_adjust(producer)) return;
        --producer;
        if ((producer->insn & 31u) != input) return;
    }
    if (plain_adjust(producer) || producer->gadget == g_product ||
        (producer->gadget == g_logical_immediate && !(producer->insn & (3u << 29))) ||
        (producer->gadget == g_alu_run && producer->arg == 1))
        producer->gadget = g_flow_test;
}

// Specialize only after existing run recognition. A branch into the CMP
// or B.cond still has an independent operation. No edge crosses a unit.
static void specialize_local_exit(Op *op, size_t before, size_t left) {
    _Static_assert(FN_CODE_WORDS <= INT16_MAX, "local branch displacement");
    if (left < 2 || (op->gadget != g_compare_branch && op->gadget != g_flags_branch)) return;
    int delta = (int)aarch64_sign_extend((op[1].insn >> 5) & 0x7ffffu, 19);
    if (delta < -(int)before - 1 || delta >= (int)left - 1) return;
    // The standalone B.cond reads insn only. Keep its original entry.
    op[1].arg = (uint32_t)delta << 16 | condition_mask(op[1].insn & 15u);
    if (before && op[-1].gadget == g_alu_run && op[-1].arg == 1 && register_move(op[-1].insn))
        set_op(op - 1, g_move_test, op->gadget == g_compare_branch);
    if (op->gadget == g_flags_branch) {
        op->gadget = g_local_flags;
        specialize_flow(op, before);
        return;
    }
    op->gadget = g_local_compare;
    specialize_flow(op, before);
    if (!before || op[-1].gadget != g_scalar || !(op[-1].insn & (1u << 22))) return;
    unsigned rt = op[-1].insn & 31u;
    if (rt != 31 && (rt == ((op->insn >> 5) & 31u) || rt == op->arg)) op[-1].gadget = g_load_compare;
}

// Forward adjacent results, committing any live or fault-visible values.
// Match the entry only. Branches to the middle execute independently.
static void specialize_forwarding(Op *op, size_t left) {
    if (left < 2) return;
    unsigned rd = op->insn & 31u, rn = (op->insn >> 5) & 31u;
    if (rd == 31) return;
    uint32_t next = op[1].insn;
    if (op->gadget == g_scalar && (op->insn & (1u << 22))) {
        if ((op->insn >> 30) == 3 && plain_offset(op + 1) && (next & (1u << 22)) &&
            ((next >> 5) & 31u) == rd) {
            op->gadget = g_load_indirect;
            return;
        }
        int test = (op[1].gadget == g_cbz || op[1].gadget == g_tbz) && (next & 31u) == rd;
        int shift_test = left >= 3 && op[1].gadget == g_exec &&
                         (next & 0x7fe0ffffu) == (0x1ac02400u | rd << 5 | rd) &&
                         op[2].gadget == g_tbz && (op[2].insn & 31u) == rd;
        if (test && op[1].gadget == g_tbz && left >= 3 && rn != 31 && rn != rd &&
            (op->arg == WINDOW_UNSIGNED || (op->arg == WINDOW_IMM9 && !(op->insn & 0xc00u))) &&
            plain_offset(op + 2) && (op[2].insn & 0x4003e0u) == (0x400000u | rn << 5)) {
            set_op(op, g_guarded_load, 0);
        } else if (test || shift_test) {
            op->gadget = g_load_test;
        } else if (op[1].gadget == g_add_immediate && !(next & (1u << 29)) &&
                   (next & 1023u) == (rd << 5 | rd)) {
            if (left >= 3 && op->arg == WINDOW_UNSIGNED && rd != rn && plain_scalar(op + 2, WINDOW_UNSIGNED) &&
                op[2].insn == (op->insn ^ (1u << 22)))
                op->gadget = g_load_adjust_store;
            else op->gadget = g_load_adjust;
        }
    } else if (op->gadget == g_add_immediate && (op->insn >> 31) && !(op->insn & (1u << 29)) &&
               left >= 3 && rn != 31 && rn != rd && plain_scalar(op + 1, WINDOW_UNSIGNED) &&
               (next >> 30) == 3 && !(next & (1u << 22)) && (next & 31u) == rd &&
               plain_scalar(op + 2, WINDOW_UNSIGNED) && (op[2].insn & (1u << 22)) &&
               ((op[2].insn >> 5) & 31u) == rn) {
        op->gadget = g_adjust_store_load;
    } else if (op->gadget == g_bic && op[1].gadget == g_exec &&
               (next & 0x7fe0ffffu) == (0x4a000000u | rd << 5 | rd)) {
        op->gadget = g_bic_xor;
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
    if (!req->single_step && !req->breakpoint_count) {
        for (size_t w = 0; w + 2 < FN_CODE_WORDS; ++w) specialize_exclusive_add(&ops[w]);
        for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
            size_t left = FN_CODE_WORDS - w;
            if (left >= 8) specialize_compare_bytes(&ops[w]);
            specialize_scan(&ops[w], left);
            specialize_scan_loop(&ops[w], w, left);
            specialize_bulk(&ops[w], left);
            specialize_run(&ops[w], left);
            specialize_memory(&ops[w], left);
            specialize_address(&ops[w], left);
            specialize_registers(&ops[w], left);
            specialize_local_exit(&ops[w], w, left);
            specialize_forwarding(&ops[w], left);
            if (ops[w].gadget == g_plt || ops[w].gadget == g_literal) unit->has_reads = 1;
        }
        // Both local exits must already be finalized. Keep the second
        // entry untouched for branches directly into the second block.
        for (size_t w = 0; w + 3 < FN_CODE_WORDS; ++w) {
            Op *op = ops + w;
            if (op->gadget != g_flow_test || op[1].gadget != g_local_flags ||
                op[3].gadget != g_flow_test || (op->insn & 0x1f800000u) != 0x11000000u ||
                (op[1].insn & 0x4000001fu) != 0x4000001fu ||
                (op[3].insn & 0x7f800000u) != 0x12000000u) continue;
            unsigned rd = op->insn & 31u, rn = (op->insn >> 5) & 31u;
            unsigned source = (op[3].insn >> 5) & 31u;
            if ((op[3].insn & 31u) == rd && (source == rn || source == rd)) op->gadget = g_test_pair;
        }
    }
    // published_target relies on this exact layout.
    // Operation w is (1 + w) operations of 16 bytes, 4 words each, from the start.
    for (size_t g = 0; g < FN_OFFSET_GROUP_COUNT; ++g) offsets->base[g] = (uint16_t)(4 * (1 + g * FN_OFFSET_GROUP_WORDS));
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) offsets->delta[w] = (uint8_t)(4 * (w % FN_OFFSET_GROUP_WORDS));
    size_t bytes = (sizeof(ThreadedUnit) + UNIT_OPS * sizeof(Op) + pool_count * sizeof(uint64_t) + 15) & ~(size_t)15;
    *out = (AArch64TranslateResult){
        .code = (uint32_t *)code, .code_bytes = bytes, .main_code_bytes = bytes, .offsets = {.compact = offsets},
    };
    return 0;
}

// This is still the private, unpublished result of threaded_translate_page.
// Only aligned integers can be bound. PC-relative addresses do not carry
// tags and must be the same addresses the memory manager checked.
void aarch64_threaded_bind_reads(AArch64TranslateResult *out, uint64_t guest_page,
                                 AArch64ReadEpoch epoch_for, void *context) {
    ThreadedUnit *unit = (ThreadedUnit *)out->code;
    if (!unit->has_reads) return;
    Op *ops = (Op *)(unit + 1);
    size_t capacity = sizeof(*unit) + UNIT_OPS * sizeof(Op) + POOL_MAX * sizeof(uint64_t);
    size_t used = out->code_bytes;
    for (size_t w = 0; w < FN_CODE_WORDS && used + sizeof(BoundRead) <= capacity; ++w) {
        Op *op = ops + w;
        uint64_t pc = guest_page + w * 4, addr;
        unsigned width = 8;
        if (op->gadget == g_plt) {
            addr = adr_value(op->insn, pc) + ((op[2].insn >> 10) & 4095u);
        } else if (op->gadget == g_literal && !(op->insn & (1u << 26))) {
            addr = literal_address(op->insn, pc);
            if ((op->insn >> 30) != 1) width = 4;
        } else continue;
        if ((addr & (width - 1)) || addr >> GUEST_WINDOW_ADDRESS_BITS ||
            (unit->window == AARCH64_WINDOW_LINEAR_4G && addr >> 32)) continue;
        const _Atomic uint64_t *epoch = epoch_for(context, addr, width);
        if (!epoch) continue;
        BoundRead *slot = (BoundRead *)((unsigned char *)out->code + used);
        slot->epoch = epoch;
        slot->expected = atomic_load_explicit(epoch, memory_order_relaxed);
        atomic_init(&slot->state, READ_EMPTY);
        if (op->gadget == g_literal) op->gadget = g_external_literal;
        op->arg = (uint32_t)((uintptr_t)slot - (uintptr_t)op);
        used += sizeof(*slot);
    }
    out->main_code_bytes = out->code_bytes = (used + 15u) & ~(size_t)15u;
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
        // Never divert a partially executed gadget. Leave the old array before handling
        // the kick: the handler can invalidate it, change PC or switch the address space.
        if (atomic_load_explicit(&s->threaded.interrupt_pending, memory_order_relaxed) &&
            atomic_exchange_explicit(&s->threaded.interrupt_pending, 0, memory_order_acquire)) {
            s->threaded.monitor = 0;
            uintptr_t next = come_back(s, aarch64_shadow_handle_async_signal(s, pc));
            if (next) return next;
            continue;
        }
        const Op *op = aarch64_shadow_threaded_lookup(s, pc);
        uintptr_t next = op->gadget(s, op, pc);
        if (next) return next;
    }
}
