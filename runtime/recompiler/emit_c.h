#ifndef ELF_RUNTIME_RECOMPILER_EMIT_C_H
#define ELF_RUNTIME_RECOMPILER_EMIT_C_H

// The C of a function (refactor/63-recompiler.md, section 0.3), at one of six levels so far.
//
// RC_LEVEL_STATE is the lowest: every operation of the IR one statement, the guest's registers
// the bytes of its state. It is the interpreter with the function's code fixed: what each statement
// computes is arch/ir/ir_ops.h's, which the emitted file includes through recompiler/emitted.h.
// Nothing is recovered there; it is where every higher level starts from and where a function
// stays that cannot be raised.
//
// RC_LEVEL_LOCALS keeps the guest's registers and flags in C variables while the function runs
// (emit_c.c, "Slots"): read from the state where the function is entered, written back wherever it
// leaves, and around whatever else reads or writes the state (a helper, a span of it). The
// statements and their order are the lowest level's, so the state is the same wherever the
// function leaves, a failed memory access included; no assumption is made.
//
// RC_LEVEL_FLAGS, beyond that, computes the flags a block ends with only where they are read or
// the state is needed whole (emit_c.c, "The flags"), by the plan arch/ir/ir_flags.h makes of the
// function's blocks. The state is still the same wherever the function leaves.
//
// One file holds any number of functions and ends with their table:
//
//   rc_emit_c_begin(&e, out, level);
//   rc_emit_c_function(&e, f, why, sizeof why);   // once a function; one that is refused writes nothing
//   rc_emit_c_end(&e);                            // const RcEmitted rc_emitted[]; const size_t rc_emitted_count;

#include "frame.h"
#include "stack.h"
#include "types.h"
#include "values.h"

#include <stddef.h>
#include <stdio.h>

//
// RC_LEVEL_VALUES is written from the function's values (values.h) instead: an operation nothing
// needs is not written, which is most of the flags, and the flags are right only where somebody
// reads them: where the function leaves with them not right it says so (RcEnv.flags_unspecified).
// The registers are right wherever it leaves, as at the other levels.
//
// RC_LEVEL_EXPRESSIONS is that with one statement for what the source had as one: a value that is
// used once is written where it is used (emit_c.c, "Expressions"), a constant wherever it is
// used, and the integer operations C has are written with C's operators. Nothing is assumed: a
// read of a register moves only where nothing writes the register on the way.
//
// RC_LEVEL_STRUCTURE is that with the function's loops and conditionals (structure.h) written as
// C's: a jump the structure explains is not written, or is a break or a continue. Every block
// keeps its label, where the function may be entered.
// RC_LEVEL_CHECKED is that with what the analysis of the stack (stack.h) says tested where it
// would be relied on, each time the code runs (rc_check, counted in RcEnv): after a direct call
// that returned, the stack pointer is where the callee's result puts it and the registers the
// callee keeps hold what they held; at a return of a function entered at its entry, the same of
// itself. Nothing relies on them yet: the state is whole either way, a failed check only counts.
// RC_LEVEL_FRAME is that with the saved registers nobody else can see (frame.h: `variable`) held in
// variables, in a second copy of the function that is run when it is entered at its entry: there a
// store of such a register to the stack is not made (the access is still tested, and rc_elided
// told), and a load of it is the variable. Wherever that copy leaves in its middle (a failed
// access, an indirect jump or call, a callee that left) it first writes the cells it holds, so
// that whoever goes on finds the stack as the guest's own code leaves it. What differs from the
// guest's run is then only below the stack pointer, in cells that are dead: the stores never made
// of registers that were restored from variables.
// RC_LEVEL_SIGNATURES is that with what passes between functions held to what stack.h says: at a
// direct call of a function of the program, every register the callee is not said to take, keep or
// hand on (or maybe use) is given the environment's poison when it starts, and when it is back every
// register it is not said to give or keep is. A callee that reads more than it takes, or a caller
// that reads more than is given, then runs differently from the guest. What differs when the
// analysis is right is only what nobody reads, and that is what differs between two runs with two
// poisons (emitted.h).
// RC_LEVEL_CELLS is that with the function's local cells nobody else can see (frame.h) held in
// variables too, in the copy entered at the entry: a store is to the variable (the access still
// tested, the environment told), a load is the variable once it was stored in this run of the
// function and the memory before. As the saved registers, they are written where that copy leaves
// in its middle, and what differs is cells below the stack pointer once the function returned.
// RC_LEVEL_NAMES is that with the reading form's variables held to the run. The reading form names
// a register's values by variables: the writers that come together where paths meet are one, one
// that only copies another is that other, a value put into one that has no other writer is
// declared as it. The code that runs keeps a register a variable, and beside it what each of the
// reading form's variables would hold, written where the reading form's text writes it; at each
// read of a register the variable the reading form names there must hold what the register does
// (rc_check). Nothing relies on it: a failed check only counts.
typedef enum {
    RC_LEVEL_STATE,
    RC_LEVEL_LOCALS,
    RC_LEVEL_FLAGS,
    RC_LEVEL_VALUES,
    RC_LEVEL_EXPRESSIONS,
    RC_LEVEL_STRUCTURE,
    RC_LEVEL_CHECKED,
    RC_LEVEL_FRAME,
    RC_LEVEL_SIGNATURES,
    RC_LEVEL_CELLS,
    RC_LEVEL_NAMES
} RcLevel;

// What a function of the reading form names besides memory and its own variables: a register as
// the function was entered with it that is not a parameter (rc_entry, rc_frame), what a call left
// in a register that is not its result (rc_left), and the rest of the machine (a call or jump by
// address, a system call, a helper, the state's bytes).
enum { RC_NAMES_ENTRY = 2, RC_NAMES_LEFT = 4, RC_NAMES_MACHINE = 8 };

// What a call of a front end's helper computes, for the reading form: a function of what is in one
// or two vector registers that gives a vector (written where the first is) or a number, by the
// name a reader knows. The call names its registers in its arguments, the function has no
// registers: so also the arguments of the same operation on two registers of the front end's
// choice, apart from each other and from any the operation has of its own.
typedef struct RcHelperText {
    char name[32];         // of the operation: one name, one function
    uint32_t into, from;   // the state's offsets of the two registers of this call
    uint64_t a, b, c;      // the same operation as a call on registers of the front end's choice:
    uint32_t at_into, at_from; // these two
} RcHelperText;

typedef struct RcEmitC {
    FILE *out;
    RcLevel level;
    uint64_t *entries;
    size_t nentries, cap;
    int failed;
    // Set after rc_emit_c_begin: the reading form (reading.h). The same analyses, written without
    // what makes the code run beside the interpreter: no tests of accesses and no leaves, no
    // checks, a function once, with what it takes as its parameters and what it gives as its
    // result. Wants RC_LEVEL_FRAME and its analyses. It is not run: what vouches for it is the
    // running form of the same level, written from the same analyses by the same statements.
    int reading;
    // Set before rc_emit_c_reading_begin, or NULL: whether this call of the helper is such a
    // function, and which. What it touches is held against what the helper says (IrHelper.touch).
    int (*helper_text)(const IrHelper *helper, uint64_t a, uint64_t b, uint64_t c, RcHelperText *text);
    const RcTypes *types;
    const struct RcGlobals *globals; // the reading form: the variables at constant addresses, or NULL
    const struct RcRecords *records; // the reading form: the records reached through addresses, or NULL
    size_t framed; // of the functions written in the reading form, those without a stack pointer
    unsigned names; // the reading form, after rc_emit_c_function wrote one: what its text names of the machine (RC_NAMES_*)
    // The reading form: `out` is this text until the end, when the declarations it names are written
    // to `held`, the caller's file, before it.
    FILE *held;
    char *text;
    size_t text_size;
} RcEmitC;

void rc_emit_c_begin(RcEmitC *e, FILE *out, RcLevel level);
// 0, or -1 with the reason in `why` when the function holds an operation this level does not
// write (nothing of it is written then).
// `stack` is needed from RC_LEVEL_CHECKED on, and may be NULL below.
// After rc_emit_c_begin at RC_LEVEL_FRAME: what follows is the reading form, and the program's
// functions are declared.
// `types` (types.h), or NULL: every register is then 64 bits of no kind.
struct RcRecords;
struct RcGlobals;
void rc_emit_c_reading_begin(RcEmitC *e, const RcStack *stack, const RcTypes *types, const struct RcRecords *records,
                             const struct RcGlobals *globals);
// Beside the reading form in the file named `reading` (as an #include names it): each of its
// functions (`written`: by the program's index, 1 for those rc_emit_c_function wrote, with the
// RcEmitC.names it left) called from a state, and the table of them (emitted.h, RcReadingRun
// rc_reading_run[], rc_reading_run_count), so that a function of the reading form can be run by
// itself, with the functions it calls, and held against the interpreter.
void rc_emit_c_reading_run(FILE *out, const RcStack *stack, const RcTypes *types, const struct RcRecords *records, const uint8_t *written,
                           const char *reading);
// `frames` from RC_LEVEL_FRAME on.
int rc_emit_c_function(RcEmitC *e, const RcFunc *f, const RcFuncValues *values, const RcStack *stack, const RcFrames *frames,
                       char *why, size_t why_size);
// 0, or -1 when memory ran out or writing failed along the way.
int rc_emit_c_end(RcEmitC *e);

#endif
