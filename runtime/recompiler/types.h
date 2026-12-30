#ifndef ELF_RUNTIME_RECOMPILER_TYPES_H
#define ELF_RUNTIME_RECOMPILER_TYPES_H

// What the registers a function takes and gives are, as far as the program's own code says:
//  - how many of their bits anybody reads, and of a result how many the function writes: one that
//    is extended from 32 bits at every return is 32 bits whoever reads it;
//  - (the bits read) A function reads less than a register when every use
//    of what it held at entry does (rc_bits_wants), a use by a callee counting for what the callee
//    reads of it, and a result when every caller of the function does;
//  - whether they are addresses: used as the address of an access, as they are or with a constant
//    added, in the function or by a callee it hands them to; a result, when a caller uses it so;
//  - whether a narrow one is extended with its sign somewhere.
// Of two parts added that are no constants, the address is the one that is not extended from
// fewer bits, shifted or multiplied when the other is; else neither is followed. A register a run saw hold what is no address (RcSource.not_address) is not
// called one, and nothing is concluded from it about where it came from. The rest is a reading of
// the code: a function called by an address no run saw may have callers that read more of its
// result.
#include "stack.h"

typedef struct RcType {
    uint8_t bits;      // 0: nobody reads it; 8, 16, 32, 64
    uint8_t address;   // used as an address
    uint8_t is_signed; // extended with its sign
} RcType;

typedef struct RcFuncTypes {
    uint64_t *want;  // by state offset / 8: the bits read of what the register held at entry
    uint8_t *address, *is_signed;
    uint8_t *never; // by state offset / 8: 1 when a run saw it hold what is no address, 2 when the code uses it as one all the same
    uint64_t gives_want; // the bits its callers read of its result
    uint8_t gives_narrow; // at every return the result is extended from 32 bits or fewer
    uint8_t gives_address, gives_never, called; // called: some call or jump of the program goes to it
} RcFuncTypes;

typedef struct RcTypes {
    const RcStack *s;
    RcFuncTypes *funcs;
    size_t nreg; // state offsets / 8
    uint32_t result; // the state offset results come in (the first any function gives), or UINT32_MAX
    uint32_t rounds;
} RcTypes;

// 0, or -1 without memory (nothing is then held).
int rc_types_build(RcTypes *t, const RcStack *s, const RcSource *source);
void rc_types_destroy(RcTypes *t);
RcType rc_types_takes(const RcTypes *t, size_t fi, uint32_t offset);
RcType rc_types_gives(const RcTypes *t, size_t fi);
// In C: "uint32_t", "int32_t", "ptr_t", ...
const char *rc_type_name(RcType ty);
// As text, a function a line.
void rc_types_print(const RcTypes *t, FILE *out);

#endif
