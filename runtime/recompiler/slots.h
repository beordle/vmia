#ifndef ELF_RUNTIME_RECOMPILER_SLOTS_H
#define ELF_RUNTIME_RECOMPILER_SLOTS_H

// The slots of a function: the ranges of the guest's state its GETs and PUTs name, a register or a
// flag each. A slot is `local` when every GET and PUT that touches any of its bytes names exactly
// that range, as one kind (integer or vector), and it is not the program counter (which leaving
// writes): its value can then be followed from operation to operation (a C variable in emit_c.h,
// a variable of ssa.h). Other ranges stay bytes of the state.

#include "func.h"

typedef struct RcSlot {
    uint32_t offset, bytes;
    uint8_t v128, local, written; // written: the function has a PUT of it
    uint8_t flag;                 // inside the guest's arithmetic flags (IrGuest.flags_offset, flags_size)
    char name[24];                // "r_" and the guest's name for it, or its offset
} RcSlot;

typedef struct RcSlots {
    RcSlot *slots; // in the order the function first names them
    size_t n;
} RcSlots;

// 0, or -1 without memory (nothing is then held).
int rc_slots_build(RcSlots *s, const RcFunc *f);
void rc_slots_destroy(RcSlots *s);

// The local slot of a GET's or PUT's range, or NULL when it is bytes of the state.
const RcSlot *rc_slots_of(const RcSlots *s, const IrOp *op);

#endif
