#ifndef ELF_RUNTIME_RECOMPILER_GLOBALS_H
#define ELF_RUNTIME_RECOMPILER_GLOBALS_H

// The program's objects at addresses its code names: what `mem64(0x105d2a0)` is.
//
// A load or a store at a constant address is an access of a variable there, of the access's size;
// at a constant plus a value times the access's size, of an array there with elements of that size.
// Where accesses at one address differ in size, or overlap those at another, the variable is the
// one accessed most in the program's code, and the others stay plain accesses. An array's length is
// not known.
//
// A constant counts as an address from 64 KiB up to the top of a process's addresses.
//
// It is a reading by the code alone: a constant address computed first and used through a register
// in another block is not seen, and neither is a field of a structure at a constant address (it is
// a variable of its own here).

#include "program.h"

typedef struct RcGlobal {
    uint64_t at;
    uint32_t bytes;  // of the variable, or of an element
    uint8_t array;
    uint8_t declared;
    uint32_t uses;   // accesses in the program's code
} RcGlobal;

typedef struct RcGlobals {
    RcGlobal *all; // by address, then size, then scalar before array
    size_t n;
    size_t declared;
} RcGlobals;

// 0, or -1 without memory (nothing is then held).
int rc_globals_build(RcGlobals *g, const RcProgram *p);
void rc_globals_destroy(RcGlobals *g);

// What the operation k of a block accesses, when it is a load or a store of that shape: the address
// and, of an array's element, the value (of the block) that counts the elements, else IR_NONE.
int rc_globals_access(const RcProgram *p, const IrBlock *b, uint32_t k, uint64_t *at, uint32_t *bytes, IrValue *index);

// The declared variable such an access is of (a scalar access at an array's address is of its
// element 0), or NULL.
const RcGlobal *rc_globals_at(const RcGlobals *g, uint64_t at, uint32_t bytes);

// As C: `extern uint64_t g_105d2a0;`, `extern uint32_t g_105e000[];`.
void rc_globals_declare(const RcGlobals *g, FILE *out);
// Where they are, for a linker: a line `g_ADDRESS = 0xADDRESS;` each, so that the reading form
// linked with it finds each variable in the guest's memory at its own address.
void rc_globals_place(const RcGlobals *g, FILE *out);

#endif
