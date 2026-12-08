// The interpreter's block cache under a budget (runtime/arch/ir/ir_cache.h): blocks are counted in
// generations, the oldest go past the budget, and a block that keeps running stays however many
// others come and go. The code is a page of one-instruction blocks (RET), read from a buffer.

#include "../../core/check.h"
#include "arch/ir/ir_cache.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"

#include <string.h>

enum { BASE = 0x400000, BLOCKS = 4096, STRIDE = 16 };

static unsigned char code[BLOCKS * STRIDE];
static unsigned lifted; // lifts since the count was last cleared

static size_t fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    (void)ctx;
    if (pc < BASE || pc >= BASE + sizeof code) return 0;
    size_t left = (size_t)(BASE + sizeof code - pc);
    size_t n = max < left ? max : left;
    memcpy(out, code + (pc - BASE), n);
    return n;
}

static int lift(void *ctx, IrBlock *b, uint64_t pc) {
    X86LiftSource source = {ctx, fetch};
    X86LiftOptions options = {0};
    ++lifted;
    return x86_lift_block(b, pc, &source, &options);
}

static const IrCacheHost host = {NULL, &x86_ir_guest, fetch, NULL, lift, NULL, NULL};

static uint64_t block(unsigned i) { return BASE + (uint64_t)i * STRIDE; }

int main(void) {
    memset(code, 0xc3, sizeof code); // RET everywhere: a block of one instruction at each address

    // Without a budget every block stays: running them all again lifts nothing.
    IrCache all;
    CHECK_EQ(ir_cache_init(&all, 14, 0), 0);
    for (unsigned i = 0; i < BLOCKS; ++i) CHECK(ir_cache_block(&all, &host, block(i)) != NULL);
    size_t per_block = all.bytes / BLOCKS;
    CHECK(per_block > 0);
    lifted = 0;
    for (unsigned i = 0; i < BLOCKS; ++i) CHECK(ir_cache_block(&all, &host, block(i)) != NULL);
    CHECK_EQ(lifted, 0);
    CHECK_EQ(all.aged, 0);
    ir_cache_destroy(&all);

    // A budget of a quarter of them: what the blocks hold stays near it (a generation's share
    // over), however many come; a hot block used between every other stays, never lifted again.
    IrCache some;
    size_t budget = per_block * BLOCKS / 4;
    CHECK_EQ(ir_cache_init(&some, 14, budget), 0);
    CHECK(ir_cache_block(&some, &host, block(0)) != NULL);
    for (unsigned round = 0; round < 3; ++round)
        for (unsigned i = 1; i < BLOCKS; ++i) {
            lifted = 0;
            CHECK(ir_cache_block(&some, &host, block(0)) != NULL);
            CHECK_EQ(lifted, 0);
            CHECK(ir_cache_block(&some, &host, block(i)) != NULL);
            CHECK(some.bytes <= budget + budget / IR_CACHE_SHARES + per_block * 4);
        }
    CHECK(some.aged > 0);
    // The cold blocks went: the first ones of the last round are lifted again.
    lifted = 0;
    CHECK(ir_cache_block(&some, &host, block(1)) != NULL);
    CHECK_EQ(lifted, 1);
    ir_cache_destroy(&some);
    printf("%zu bytes a block; a budget of %zu kept the hot block\n", per_block, budget);
    return 0;
}
