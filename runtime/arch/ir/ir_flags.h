// The guest's condition flags between the blocks of one module (refactor/39-aot.md, section 10.15).
//
// A block sets every flag again and again, and what comes after it nearly always sets them before
// anything reads them. The flags are a function of a value or two, so what an edge has to carry is
// which function (a recipe) and those values (its leaves): the flags themselves are computed only
// where something reads them, or where the module is left before they are set again. A value that a
// register of the guest still holds until then is not carried either: the recipe reads the register.
//
// This is the analysis, of any guest whose IrGuest names its flags; how an edge carries a recipe is
// the back end's (wasm.c).

#ifndef VMIA_ARCH_IR_IR_FLAGS_H
#define VMIA_ARCH_IR_IR_FLAGS_H

#include "ir.h"

#include <stddef.h>
#include <stdint.h>

enum {
    IR_FLAGS_LEAVES = 2,   // the most values an edge carries for a recipe
    IR_FLAGS_HELD = 3,     // the most values a recipe reads from the guest's state
    IR_FLAGS_RECIPES = 64, // the most distinct recipes of a module
};

// Of an operation of a block that defers its flags.
enum {
    IR_FLAGS_PUT = 1,    // one of the PUTs that leave the flags the block ends with
    IR_FLAGS_ONLY = 2,   // a value nothing but those PUTs needs: computed where they are
    IR_FLAGS_RECIPE = 4, // part of the recipe: with the PUTs, all it takes from the leaves on
};

typedef struct IrFlagsBlock {
    // Entered with its flags pending: nothing reads the flags it is entered with, on any way from
    // it, and wherever it can be left they are either all as at entry or all set again.
    uint8_t pending_in;
    uint8_t leaves; // how many of leaf[]
    uint8_t held; // how many of held_value[]
    uint32_t first_write; // the first operation that sets a flag; nops: none does
    uint32_t recipe; // one-based: the block defers its last PUTs of the flags; 0: it does not
    IrValue leaf[IR_FLAGS_LEAVES];
    // Values that the state holds at held_at[] where the block ends, and until the flags are set.
    IrValue held_value[IR_FLAGS_HELD];
    uint32_t held_at[IR_FLAGS_HELD];
    // Of a block with pending_in: the 8-byte units of the state (the first 64) that it, or a block it
    // goes on to with the flags still pending, may have written where it is left with them pending.
    uint64_t clobbers;
    const uint8_t *mark; // IR_FLAGS_* of each operation (recipe != 0)
} IrFlagsBlock;

typedef struct IrFlagsPlan {
    IrFlagsBlock *blocks; // by index in the module
    uint32_t any_pending; // whether any block is entered so
    uint32_t recipes;
    uint32_t recipe_block[IR_FLAGS_RECIPES]; // a block that ends with recipe i + 1
    uint8_t *marks;
} IrFlagsPlan;

// Analyses the `count` blocks of a module; `order` sorts them by pc. 0, or -1 without memory (the
// plan is then empty, and every block writes its flags).
int ir_flags_plan(IrFlagsPlan *plan, const IrBlock *const *blocks, const uint32_t *order, size_t count);
void ir_flags_plan_destroy(IrFlagsPlan *plan);

#endif
