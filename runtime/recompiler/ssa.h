#ifndef ELF_RUNTIME_RECOMPILER_SSA_H
#define ELF_RUNTIME_RECOMPILER_SSA_H

// A function's values in one numbering, and where each read of a register gets its value from
// (refactor/63-recompiler.md, section 0.13). Every analysis above one block asks this.
//
// Inside a block the IR is already in SSA form: an operation's result is a value. What a block does
// not say is which write a GET reads. Here each GET of a local slot (slots.h) has its *writer*:
//   - a PUT of the slot (the value is the PUT's operand),
//   - a definition that is no operation (RcDef): the slot as the function was entered with it
//     (ENTRY), as something that may write any of the state left it (AFTER: a helper, a call, a
//     system call, an indirect jump), or whichever of several writers the path came with (PHI).
// The values of a function are numbered: the operation k of block i is base[i] + k, and the
// definitions follow the operations.
//
// Calls, system calls, helpers and indirect jumps define every slot anew, so nothing is assumed of
// what runs there: emitted code writes the state whole before each and reads it again after.
//
// Which values are needed depends on who may look at the state where the function leaves; that is
// a parameter (RcSees), not built in.

#include "slots.h"

// An operation whose value is the same whatever its operand holds: 0 for x ^ x and x - x, every bit
// set for the lanes of x compared equal with x; the way a register is cleared or filled, a vector
// register too. It does not read its operand: nothing is needed for it, and it is no use of a value.
typedef enum { RC_FIXED_NOT, RC_FIXED_ZERO, RC_FIXED_ONES } RcFixed;
static inline RcFixed rc_fixed(const IrOp *op) {
    if (op->a == IR_NONE || op->a != op->b) return RC_FIXED_NOT;
    if (op->ty == IR_V128) return op->op == IR_XOR || op->op == IR_VSUB || op->op == IR_VCMPGT ? RC_FIXED_ZERO : op->op == IR_VCMPEQ ? RC_FIXED_ONES : RC_FIXED_NOT;
    return (op->op == IR_XOR || op->op == IR_SUB) && op->ty >= IR_I8 && op->ty <= IR_I64 ? RC_FIXED_ZERO : RC_FIXED_NOT;
}

typedef uint32_t RcValue;
#define RC_NO_VALUE UINT32_MAX

typedef enum { RC_DEF_ENTRY, RC_DEF_AFTER, RC_DEF_PHI } RcDefKind;

// Why a slot is defined anew after an operation (RC_DEF_AFTER).
typedef enum {
    RC_AFTER_HELPER,  // CALL, CALL_IF, LOAD_STATE, STORE_STATE
    RC_AFTER_CALL,    // the block ends with a call of the guest's
    RC_AFTER_SYSCALL, // with a system call
    RC_AFTER_JUMP,    // with an indirect jump that is no call
} RcAfter;

typedef struct RcDef {
    uint8_t kind;  // RcDefKind
    uint8_t after; // RC_DEF_AFTER: RcAfter
    uint32_t slot; // index in the function's slots
    uint32_t block;
    uint32_t op;          // RC_DEF_AFTER: the operation, or the block's nops for its terminator
    uint32_t args, nargs; // RC_DEF_PHI: its writers in phi_args[], one for each edge into the block
                          // (in the order of RcFunc.by_to), then the entry's for the entry block
    RcValue same;         // RC_DEF_PHI: the one writer it always is, or RC_NO_VALUE
} RcDef;

// Who looks at the arithmetic flags (RcSlot.flag) where the function leaves. Every other slot is
// looked at wherever it leaves: a failed access hands the registers to whoever handles it.
typedef struct RcSees {
    uint8_t flags_at_fault;      // a failed access, a trap
    uint8_t flags_at_return;     // a return: the caller
    const uint8_t *flags_at_call; // of each of the function's calls (RcFunc.calls): the callee; NULL: every one
} RcSees;

typedef struct RcSsa {
    const RcFunc *f;
    const RcSlots *slots;
    uint32_t *base; // of each block; base[nblocks] is the number of operations
    RcDef *defs;    // the value base[nblocks] + i is defs[i]
    size_t ndefs, defs_cap;
    RcValue *phi_args;
    size_t nphi_args, phi_args_cap;
    RcValue *reach;    // of each operation: a GET of a local slot's writer, else RC_NO_VALUE
    RcValue *in, *out; // [block * slots->n + slot]: the slot's writer where the block starts and ends
    RcValue *before;   // of each definition: rc_ssa_before
    uint8_t *live;     // of each value, after rc_ssa_live: it is needed
    int failed;
} RcSsa;

// 0, or -1 without memory (nothing is then held).
int rc_ssa_build(RcSsa *s, const RcFunc *f, const RcSlots *slots);
void rc_ssa_destroy(RcSsa *s);

// Marks the values that are needed when `sees` look at the flags (NULL: everyone, everywhere): an
// operation with an effect, what a leave shows, and what those are computed from. 0, or -1
// without memory.
int rc_ssa_live(RcSsa *s, const RcSees *sees);

// Every read of a slot by an operation that reads the state on its own and says which of it
// (rc_slots_said: a call of a helper): the operation, the slot, the value it reads there, its
// writer, and which of it it needs (rc_slot_needed_by: none, when it only leaves it as it was). What
// a GET reads is `reach`. 0, or -1 without memory.
typedef void RcSaidRead(void *ctx, RcValue op, uint32_t slot, RcValue writer, uint64_t needed);
int rc_ssa_said_reads(const RcSsa *s, RcSaidRead *read, void *ctx);

// After rc_ssa_live: the slots that come into the function from outside and are read there, as
// bits by slot index (words of rc_ssa_words): `entry`, those a needed GET, or a call of a helper
// that says what it reads, reads as the function
// was entered with them (through PHIs); `after` (one such set for each of the function's calls, or
// NULL), those it reads as that call left them. A slot a leave only shows is not read here. 0, or
// -1 without memory.
// With `bits` (bits.h) a read counts when some bit of it is wanted, not when it is needed; what a
// helper's call leaves of a register as it was is read when those who read the register after it
// want it.
int rc_ssa_reads_outside(const RcSsa *s, const uint64_t *bits, uint64_t *entry, uint64_t *after);
static inline size_t rc_ssa_words(const RcSsa *s) { return (s->slots->n + 63) / 64 + !s->slots->n; }

// before[k], of each definition k made after an operation (RC_DEF_AFTER): the slot's writer just
// before that operation; RC_NO_VALUE of the others. `before` has room for ndefs.
void rc_ssa_before(const RcSsa *s, RcValue *before);

// The writer a value stands for: itself, or what a PHI that is always one writer is.
RcValue rc_ssa_writer(const RcSsa *s, RcValue v);

// Counts, for whoever reports: PUTs of local slots, and how many of them are not needed.
void rc_ssa_count(const RcSsa *s, size_t *puts, size_t *dead_puts, size_t *phis);

#endif
