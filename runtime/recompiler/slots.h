#ifndef ELF_RUNTIME_RECOMPILER_SLOTS_H
#define ELF_RUNTIME_RECOMPILER_SLOTS_H

// The slots of a function: the ranges of the guest's state its GETs and PUTs name, a register or a
// flag each, and the vector registers its helpers' calls say they touch (ir_call_touch). A slot is `local` when every GET and PUT that touches any of its bytes names exactly
// that range, as one kind (integer or vector), and it is not the program counter (which leaving
// writes): its value can then be followed from operation to operation (a C variable in emit_c.h,
// a variable of ssa.h). Other ranges stay bytes of the state.

#include "func.h"

typedef struct RcSlot {
    uint32_t offset, bytes;
    uint8_t v128, local, written; // written: the function has a PUT of it, or a helper's call that may write it
    uint8_t flag;                 // inside the guest's arithmetic flags (IrGuest.flags_offset, flags_size)
    // Not a register one function hands another but a word of the thread's state everybody shares:
    // the x87 words, MXCSR, the direction flag. An integer of another size than a register's, or
    // one inside a longer span a helper's call touches (it keeps those words together).
    uint8_t shared;
    char name[24];                // "r_" and the guest's name for it, or its offset
} RcSlot;

typedef struct RcSlots {
    RcSlot *slots; // in the order the function first names them
    size_t n;
} RcSlots;

// 0, or -1 without memory (nothing is then held).
// `carried` (or NULL): slots the function has whether it names them or not, because what they
// hold goes through it from its caller to its callees and back, or from one callee to another
// (the flags, and vector registers: values.h).
int rc_slots_build(RcSlots *s, const RcFunc *f, const RcSlots *carried);
void rc_slots_destroy(RcSlots *s);

// The local slot of a GET's or PUT's range, or NULL when it is bytes of the state.
const RcSlot *rc_slots_of(const RcSlots *s, const IrOp *op);

// Of an operation that reads or writes the state on its own (a helper's call, a span of the state
// moved to memory or from it): whether it may read the slot, and whether it may write it. A helper
// says which of the state it touches, of this call of block `b` where its arguments say
// (ir_call_touch) and else of any call (IrHelper.reads, IrHelper.writes), or not: then any of it.
// What it may write it may also leave, or write in part: who needs the slot after it needs it before.
int rc_slot_read_by(const RcSlot *slot, const IrBlock *b, const IrOp *op);
int rc_slot_written_by(const RcSlot *slot, const IrBlock *b, const IrOp *op);
// Which of the slot it needs for what it does, as bits.h counts them (a vector register's bytes, any
// other slot's bits), and which of what it leaves there it makes itself: the rest it leaves as it
// was. By the call's word (IrHelperTouch.exact); else all of what it may read, and none made.
#define RC_VECTOR_BYTES UINT64_C(0xffff)
uint64_t rc_slot_needed_by(const RcSlot *slot, const IrBlock *b, const IrOp *op);
uint64_t rc_slot_made_by(const RcSlot *slot, const IrBlock *b, const IrOp *op);
// Whether the operation reads the state on its own and says which of it: rc_slot_read_by() is then
// what it reads, not only what it may.
int rc_slots_said(const IrOp *op);

#endif
