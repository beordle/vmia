#ifndef ELF_RUNTIME_RECOMPILER_FRAME_H
#define ELF_RUNTIME_RECOMPILER_FRAME_H

// A function's frame: the cells of the stack it reads and writes at a known place, and which of
// them nobody else can see.
//
// A cell is a run of bytes at "the stack pointer at entry plus a constant" that the function's own
// loads and stores name (stack.h knows where each address is). What it is:
//
//   - the return address (the 8 bytes at +0), an argument (above it);
//   - a saved register: all that is stored there is what a register held at entry, and the function
//     returns with that register as entered (RcFuncStack.keeps);
//   - a local: anything else below the return address.
//
// Who else can see it:
//
//   - `reachable`: an address of the frame at or below it left the function's hands: it was stored,
//     computed with (an index, a mask), handed to a callee in a register the callee takes, or to
//     somebody unknown in a register the program's functions do not keep. Whoever has that address
//     can reach every cell from it upward (how far an object goes is not known: a guess that it ends
//     somewhere short of the saved registers would be one nobody could check).
//   - `passed`: a known callee loads it as an argument on the stack.
//   - `maybe_passed`: it is in the run of cells at the bottom of the frame at a call of somebody
//     unknown, where arguments on the stack would be (a guess on the safe side); or in the run from
//     where an address leads that a known callee lets out of its hands: one that takes a variable
//     number of arguments hands on where they are, and whoever it hands that to reads them.
//
// A cell none of these holds for, in a frame that is `whole` (the stack pointer is known wherever
// the function is), is private: only the function's own loads and stores at known places touch it.
// That is what may become a variable of the function. It rests on one guess, stack.h's: a store
// that is not at a known place of the frame (through a pointer that came from elsewhere) does not
// write the frame. The run can refute it: rc_frame_private says which bytes, and whoever runs the
// program may see whether a call left them as they were.

#include <stdio.h>

#include "stack.h"

typedef enum { RC_CELL_LOCAL, RC_CELL_SAVED, RC_CELL_RETURN, RC_CELL_ARGUMENT } RcCellKind;

typedef struct RcCell {
    int64_t at;      // from the stack pointer at entry
    uint32_t bytes;
    uint32_t loads, stores; // of the function, at exactly this place or inside it
    uint32_t saved;  // RC_CELL_SAVED: the register's state offset
    uint8_t kind;    // RcCellKind
    uint8_t mixed;   // accessed as cells of several sizes or places that overlap
    uint8_t reachable, passed, maybe_passed;
    // A private cell that code which runs the function from its entry may hold in a variable
    // instead of the stack. A saved register: every store to it is of the register as entered,
    // every load of it is known to read that (stack.h followed it there), and no load of it comes
    // after another without a store between (so after a load nobody reads the cell again: it is
    // dead). A local of 1, 2, 4 or 8 bytes: every access of the function that touches it is a load
    // or a store of exactly the cell.
    uint8_t variable;
    // A saved register's cell that is all a variable is, but for one thing: an address of the frame
    // that left lies below it, so whoever has that address could reach it, or it lies where a
    // callee nobody knows may have arguments on the stack. That nobody writes a saved register
    // through such an address is what `keeps` already rests on (stack.h), and nobody passes one as
    // an argument; the code that runs does not rely on either here, the reading form does.
    uint8_t kept;
    // A local of 8 bytes that is all a variable is, but for one thing: it lies where a callee the
    // program has takes a word of the stack. The reading form, which writes that word at the call
    // as an argument, holds it in a variable too; that the callee does not write its argument for
    // the caller to load is what it rests on there. The code that runs does not.
    uint8_t argument;
    // Nothing but where calls the function makes leave their return address: every store to it is
    // of a constant at the place the stack pointer has when a call leaves, and it is never loaded.
    uint8_t link;
    // One of its callee's words on the stack, which that one is given the address of (stack.h:
    // rc_stack_words): it does not end what starts below it.
    uint8_t word;
} RcCell;

// What of the frame is neither a variable nor a call's return address, as the objects a reader
// would take it for: from an address that left the function's hands, or from a cell such an
// address does not reach, to the next of those. This is a reading, not something the run checks:
// what is one object here may have been several, of which only the first had its address taken.
typedef struct RcObject {
    int64_t at;      // from the stack pointer at entry; below 0
    uint32_t bytes;
    uint8_t scalar;  // one cell of 1, 2, 4 or 8 bytes, which is all of it but padding
    uint8_t leaves;  // it starts where an address left
    uint8_t record;  // not a scalar, and every access the function makes of it is one of its fields: its cells, which do not overlap
    uint32_t element; // not 0: its address is used with a multiple of this many bytes added that is no constant (an array's
                      // elements; 1: bytes), and what the function accesses of it by a constant is such elements
} RcObject;

typedef struct RcFrame {
    uint8_t whole;    // the stack pointer is known at every block and operation that was reached
    uint8_t escapes;  // an address of the frame left the function's hands
    int64_t lowest;   // the lowest such address (escapes)
    RcCell *cells;    // ascending by `at`, apart
    size_t ncells;
    int64_t *left;    // every address that left (escapes), in no order, some twice
    size_t nleft, left_cap;
    int64_t *indexed; // addresses something that is no constant is added to, and the step of each:
    uint32_t *step;   // the constant that something is multiplied by, 1 when by none
    uint8_t *below;   // and whether what is added may be below 0: nothing in the code says it is not
    size_t nindexed;
    int64_t *spans;   // what the state and the frame hand each other whole (a long double, a vector register's image):
    size_t nspans;    // where each starts and ends. One thing, whatever cells it is loaded and stored by besides
    uint8_t left_lost; // not all are in `left`, or in `spans`: no objects
    uint8_t lost;      // a register that held an address of the frame is read after something not known to keep it: not whole
    RcObject *objects; // ascending, apart; only of a frame known whole
    size_t nobjects;
} RcFrame;

typedef struct RcFrames {
    const RcStack *s;
    RcFrame *funcs; // as s->funcs
} RcFrames;

// 0, or -1 without memory.
int rc_frames_build(RcFrames *fr, const RcStack *s);
void rc_frames_destroy(RcFrames *fr);

static inline int rc_cell_private(const RcFrame *f, const RcCell *c) {
    return f->whole && c->kind != RC_CELL_ARGUMENT && !c->reachable && !c->passed && !c->maybe_passed;
}

// The private cell of function fi that holds the byte at `at` (from the stack pointer at entry), or NULL.
const RcCell *rc_frame_private(const RcFrames *fr, size_t fi, int64_t at);

// The cell of function fi that is `variable` and starts at `at`, or NULL.
const RcCell *rc_frame_variable(const RcFrames *fr, size_t fi, int64_t at);

// The object of function fi that has the byte at `at`, or NULL; and the cell that starts there.
// Whether operation k of the block adds something that is no constant (*index, a value of the block)
// to a place of the frame (*at), constants added to the sum counted into the place: `x + fp` and
// -64 added to that is the place fp - 64 with x added, and so is fp + (x - 64). *less is what the place is short of the
// object meant: one counted from before its start (`a[i - 1]`) can come to lie where a call the
// function makes leaves its return address, where nothing of the function's is, and is then of
// what starts above. The address is *at - *less + the index.
int rc_frame_indexed(const RcStack *s, size_t fi, size_t block, IrValue k, int64_t *at, int64_t *less, IrValue *index);

const RcObject *rc_frame_object(const RcFrames *fr, size_t fi, int64_t at);
const RcCell *rc_frame_cell(const RcFrames *fr, size_t fi, int64_t at);

// As text, a function a line and its cells.
void rc_frames_print(const RcFrames *fr, FILE *out);

#endif
