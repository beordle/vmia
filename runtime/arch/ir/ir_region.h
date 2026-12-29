// Regions of a module's blocks (refactor/61-regions.md): sets of blocks that one entry dominates,
// each made into one function by a back end, its edges plain branches.
//
// A block that a module can be entered at, or that a jump out of a region leads to, is the root of a
// region; so is the header of a loop, which a run that stopped inside the loop comes back to.
// What a region covers beyond its root is also there as a block of its own, for who enters there:
// a region is a faster way through its blocks, never the only one.
//
// This is the analysis, which knows no guest and no back end. What it does not do: calls inside a
// region (a call and the return to it end one), and edges into a loop past its header, which leave.

#ifndef VMIA_ARCH_IR_IR_REGION_H
#define VMIA_ARCH_IR_IR_REGION_H

#include "ir.h"

#include <stddef.h>
#include <stdint.h>

enum {
    IR_REGION_BLOCKS = 48, // the most blocks of a region
    IR_REGION_OPS = 1536,  // and operations; a root is taken whatever its size
};

// In reverse postorder, the root first: a block comes after every block that dominates it, and after
// every block with an edge to it but those that close a loop.
typedef struct IrRegion {
    uint32_t count;
    uint32_t block[IR_REGION_BLOCKS]; // indices in the module
    uint8_t idom[IR_REGION_BLOCKS];   // the position of the immediate dominator (the root's: 0)
    uint8_t loop[IR_REGION_BLOCKS];   // whether an edge of the region goes back here
    uint8_t in[IR_REGION_BLOCKS];     // how many jumps of the region go on (not back) here
    uint8_t need[IR_REGION_BLOCKS];   // the most blocks a run executes from here on without going back
    uint32_t loops;
} IrRegion;

typedef struct IrRegionPlan {
    IrRegion *regions;
    size_t count;
    int32_t *rooted; // by block of the module: the region it is the root of, or -1
} IrRegionPlan;

typedef enum IrRegionEdge { IR_REGION_LEAVES, IR_REGION_ON, IR_REGION_BACK } IrRegionEdge;

// The regions of the `count` blocks of a module that have more than one block, or are a loop with a
// plan (ir_loop.h); `order` sorts the blocks by pc. 0, or -1 without memory (the plan is then empty).
int ir_region_plan(IrRegionPlan *plan, const IrBlock *const *blocks, const uint32_t *order, size_t count);
void ir_region_plan_destroy(IrRegionPlan *plan);

// Where blocks lifted one by one run through the same code: the addresses of instructions that more
// than one instruction of them goes on to, and the blocks' own. Blocks lifted again from these, and
// ended before them, no longer have copies of each other's code, and a loop that copies of its end
// had given many entries has one again. (Code that a block only now goes on to, past where all of
// them had ended, can still be another's too.) 0, or -1 without memory.
int ir_region_cuts(IrCuts *cuts, const IrBlock *const *blocks, size_t count);
void ir_region_cuts_destroy(IrCuts *cuts);

// How a jump from the block at position `from` to block `to` of the module goes: on to position *at,
// back to the header of a loop around `from` at *at, or out of the region.
IrRegionEdge ir_region_edge(const IrRegion *region, uint32_t from, uint32_t to, uint32_t *at);

#endif
