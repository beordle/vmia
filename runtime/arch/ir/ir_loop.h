// The addresses that a loop of a region uses (refactor/61-regions.md, section 10.7): each as a sum of
// the registers at the loop's header, and how far that sum moves in one round. A back end that knows
// how much memory around such an address may be used in place then knows for how many rounds no
// address needs a look, whatever the loop does meanwhile and however it ends.
//
// This is the analysis, which knows no guest, no back end and no memory.

#ifndef VMIA_ARCH_IR_IR_LOOP_H
#define VMIA_ARCH_IR_IR_LOOP_H

#include "ir_region.h"

enum {
    IR_LOOP_STREAMS = 6,   // the most streams of a loop
    IR_LOOP_TERMS = 3,     // the most registers an address is a sum of
    IR_LOOP_SLOTS = 24,    // the registers followed through a loop
    IR_LOOP_BYTES = 32768, // the most a stream covers in one round
    IR_LOOP_STEP = 4096,   // the farthest it moves in one: beyond, a look at a chunk or two lasts too few rounds
    IR_LOOP_OPS = 400,     // the most operations of a loop that a second copy is made of
};

// Accesses at constant distances of each other, or anywhere within a bound (an index of a few bits).
typedef struct IrStream {
    uint8_t terms, pc, store;     // pc: `base` is an address that moves with the code (IR_CONST_PC);
                                  // store: one of the accesses writes
    uint8_t half;                 // the addresses are the low 32 bits of the sum, zero-extended
    uint32_t off[IR_LOOP_TERMS];  // the registers, by their offset in the state,
    int32_t times[IR_LOOP_TERMS]; // each taken this many times
    uint64_t base;                // base + the terms, modulo 2^64 (`half`: 2^32): the lowest address of a round
    uint32_t bytes;               // the round's accesses are within so many bytes from there
    int32_t back, ahead;          // how far that moves in one round: back <= 0 <= ahead
} IrStream;

typedef struct IrLoop {
    uint64_t blocks; // the loop's, by position in the region
    uint32_t least;  // the fewest blocks from the header back to it
    uint32_t count;
    IrStream stream[IR_LOOP_STREAMS];
} IrLoop;

// Whether every access of the loop at `header` (a position in the region, whose `loop` it is) is in a
// stream, and one of them moves; no loop is in it, and nothing else it does could write a register or
// needs the address looked at. `of`, unless NULL, has an entry for each operation of the region,
// block by block: an access's stream + 1, else 0. 0 also without memory.
int ir_loop_plan(const IrBlock *const *blocks, const uint32_t *order, size_t count, const IrRegion *region,
                 uint32_t header, IrLoop *loop, uint8_t *of);

#endif
