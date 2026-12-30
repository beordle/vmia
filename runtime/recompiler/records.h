#ifndef ELF_RUNTIME_RECOMPILER_RECORDS_H
#define ELF_RUNTIME_RECOMPILER_RECORDS_H

// The records the program reaches through addresses it holds in values: what `mem64(v + 0x18)` is
// a field of.
//
// A value is an address of a record where a load or a store goes through it plus a constant; the
// record's places are counted from that value (the values that come together in a PHI are at the
// same place: only such are joined). Inside
// a function, two values are addresses into the same record, a known distance apart, where one is
// the other plus a constant and where both come together (a PHI): such values are one record, whose
// fields are the places and sizes of the accesses through any of them. Across a call it goes one
// way: what the callee reaches through a register it takes, the value the caller hands in that
// register has too (the fields "a callee's"), and so has the caller's value of a register after the
// call what the callee reaches through the address it returns in it. Not the other way: a callee that takes every kind of
// record through one parameter (a collector, memcpy) would make them all one.
//
// So a record here is what one function sees of what an address of its own points at, itself and
// through its callees: the same kind of record in two functions is two records, which say the same
// of it as far as each reaches. Which are the same is not said yet.
//
// This is a reading, by the code alone. Not handed on yet: an address stored in a field to what is
// loaded from it, and anything across an indirect call.

#include "stack.h"

typedef struct RcField {
    int64_t at;      // from the address the function got (as an argument, from a call, out of memory, by arithmetic): what C writes after ->
    uint32_t bytes;
    uint8_t declared; // it is a member of the record's layout
    uint32_t loads, stores; // accesses in the program's code (not in a run) through the record's own values; both 0: a callee's
    uint32_t points;        // of a layout's field: 1 + the layout it holds an address of (rc_records_points), or 0
} RcField;

typedef struct RcRecord {
    RcField *fields; // by place, then size
    size_t nfields;
    uint32_t funcs;  // 1 where the function of its values accesses it itself, else 0
    uint8_t mixed;   // two fields overlap and are not the same
    uint32_t as;     // the record it is written as: its structure (one of records[nrecords...]), or itself
    uint32_t layout; // of a structure: the structures with the same fields have the same; of the others UINT32_MAX
} RcRecord;

typedef struct RcRecords {
    const RcStack *s;
    uint8_t *framed;  // of each node: it is an address in its function's frame, and no record's
    uint32_t *first;  // of each function: its values are nodes first[i] and on; first[nfuncs] is their number
    uint32_t *parent; // union-find with distances: node = parent + delta
    int64_t *delta;
    uint32_t *record; // of each node that is a root some access or call names: its record (which may have no field), else UINT32_MAX
    uint32_t *held;   // of each root without a record whose value is loaded from a field that holds a structure's address: 1 + its layout, else 0
    uint32_t nnodes;
    RcRecord *records;
    size_t nrecords;
    size_t nstructs;   // the structures, records[nrecords ... nrecords + nstructs): see rc_records_field
    uint32_t *layouts; // of each layout, a record that has it
    size_t nlayouts;
    uint32_t *result;  // of each function: rc_records_result
    uint8_t *read;     // of each node that is a definition: bit 0, somebody reads it (the function, a callee it is handed to, a caller it is returned to); bit 1, the function or a callee does
    size_t accesses, placed; // loads and stores through a value plus a constant; and those in records of two or more fields
} RcRecords;

// 0, or -1 without memory (nothing is then held).
int rc_records_build(RcRecords *r, const RcStack *s);
void rc_records_destroy(RcRecords *r);

// Of the address the operation `k` of the block `block` of function `fi` loads from or stores to:
// the record it is in and the place in it. 0 when it is in none (the stack, a constant address, an
// address that is no value plus a constant).
int rc_records_of(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *record, int64_t *at);

// The same of the register at state `offset` as the function `fi` is entered with it.
int rc_records_parameter(const RcRecords *r, size_t fi, uint32_t offset, uint32_t *record, int64_t *at);

// A structure is what records are joined into across calls: the value a caller hands and the register
// its callee takes are addresses of one structure where their declared fields agree (no field of the
// one overlaps a different one of the other). Where they do not, they stay apart: the callee takes
// more than one kind of thing there. It is a reading: two structures whose fields happen to agree
// and that meet in such a parameter are joined.
//
// Of that access: the layout of its record's structure and the place, when the access is all of one
// of its fields; else 0.
int rc_records_field(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *layout, int64_t *at);

// Where fields overlap (one access takes two neighbours at once, another a part of one), the
// layout has the ones accessed most in the program's code that do not overlap each other: which
// of them the structure's author wrote is not known.
//
// Of the value v of a block (an operation's result): the layout of the structure it is the address of,
// when it is the address the structure's places are counted from and the structure is declared.
int rc_records_pointer(const RcRecords *r, size_t fi, uint32_t block, uint32_t v, uint32_t *layout);

// The same of a value of the function in its SSA numbering (ssa.h: an operation's result, or a
// definition: a register as entered, after a call, where writers meet).
int rc_records_value(const RcRecords *r, size_t fi, RcValue v, uint32_t *layout);

// The layout of the structure the function's result is an address of, or UINT32_MAX. It is one where
// every return of which a structure is known gives an address of that one structure; and, where no
// return says, where the callers that use the result as a structure's address all use it as that
// one (a reading: what an allocator returns is what its callers make of it, and they may differ).
// Never where no caller reads the result: what is left in the register is then no result.
uint32_t rc_records_result(const RcRecords *r, size_t fi);

// The layout of the structure the layout's 8-byte field at `at` holds an address of, or UINT32_MAX:
// what is loaded from the field and what is stored to it, wherever a structure is known of it, is an
// address of that one structure (a reading: a load or a store of which nothing is known says
// nothing, and a null address is an address of any). What is loaded from such a field and of which
// nothing else is known is then an address of that structure too (rc_records_value says so).
uint32_t rc_records_points(const RcRecords *r, uint32_t layout, int64_t at);

// Whether the layout declares a field that starts at `at`.
int rc_records_declares(const RcRecords *r, uint32_t layout, int64_t at);

// The layouts as C: `struct sN { ... }` with a member f_<place in hex> for each field and what lies
// between them as bytes, and `SN(address)`, the address as one's. `used`: by layout, whether to
// declare it, or NULL for all; those a declared field holds an address of are declared too (and
// marked in `used`).
void rc_records_declare(const RcRecords *r, uint8_t *used, FILE *out);

// As text, a record a paragraph, then a line for each register a function takes that is an address
// of one.
void rc_records_print(const RcRecords *r, FILE *out);

#endif
