#ifndef ELF_RUNTIME_RECOMPILER_RECORDS_H
#define ELF_RUNTIME_RECOMPILER_RECORDS_H

// The records the program reaches through addresses it holds in values: what `mem64(v + 0x18)` is
// a field of.
//
// A value is an address of a record where a load or a store goes through it plus a constant. Two
// values are addresses into the same kind of record, a known distance apart, where one is the
// other plus a constant, where both come together (a PHI), and where one is what a caller hands
// in a register the callee takes and the other that register as the callee is entered. Values so
// joined are one record; its fields are the places and sizes of the accesses through any of them.
//
// This is a reading, not a fact of the run: joining is by the code alone, and a function that
// takes addresses of several kinds of record through one parameter (memcpy) joins them. What says
// so is the record itself: fields that overlap with different sizes (`mixed`).
//
// Not joined yet: what a function returns with what its caller gets, and an address stored in a
// field with what is loaded from it.

#include "stack.h"

typedef struct RcField {
    int64_t at;      // from the record's start (the lowest place anything is joined at is 0)
    uint32_t bytes;
    uint32_t loads, stores; // accesses in the program's code, not in a run
} RcField;

typedef struct RcRecord {
    RcField *fields; // by place, then size
    size_t nfields;
    uint32_t funcs;  // functions with an access of it
    uint8_t mixed;   // two fields overlap and are not the same
} RcRecord;

typedef struct RcRecords {
    const RcStack *s;
    uint32_t *first;  // of each function: its values are nodes first[i] and on; first[nfuncs] is their number
    uint32_t *parent; // union-find with distances: node = parent + delta
    int64_t *delta;
    uint32_t *record; // of each node that is a root with fields: its record, else UINT32_MAX
    int64_t *low;     // of each such root: the lowest place of a field, which is the record's 0
    RcRecord *records;
    size_t nrecords;
    size_t accesses, placed; // loads and stores through a value plus a constant; and those in records of two or more fields
} RcRecords;

// 0, or -1 without memory (nothing is then held).
int rc_records_build(RcRecords *r, const RcStack *s);
void rc_records_destroy(RcRecords *r);

// Of the address the operation `k` of the block `block` of function `fi` loads from or stores to:
// the record it is in and the place in it. 0 when it is in none (the stack, a constant address, an
// address that is no value plus a constant).
int rc_records_of(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *record, int64_t *at);

// As text, a record a paragraph.
void rc_records_print(const RcRecords *r, FILE *out);

#endif
