// The interpreter's block cache under a budget (runtime/arch/ir/ir_cache.h): blocks are counted in
// generations, the oldest go past the budget, and a block that keeps running stays however many
// others come and go; askers that share the cache (IrCacheHost.owner) use each other's blocks
// where their code is the same, and not where it differs; a thread's links to blocks
// (ir_cache_links) last only while it takes them from the same cache, none of whose blocks went,
// for the same asker, mappings and mode. The code is a page of one-instruction blocks (RET), read
// from a buffer (another asker's, another buffer).

#include "../../core/check.h"
#include "arch/ir/ir_cache.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"

#include <string.h>

enum { BASE = 0x400000, BLOCKS = 4096, STRIDE = 16 };

static unsigned char code[BLOCKS * STRIDE], other[BLOCKS * STRIDE];
static unsigned lifted; // lifts since the count was last cleared

static size_t fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const unsigned char *bytes = ctx ? ctx : code;
    if (pc < BASE || pc >= BASE + sizeof code) return 0;
    size_t left = (size_t)(BASE + sizeof code - pc);
    size_t n = max < left ? max : left;
    memcpy(out, bytes + (pc - BASE), n);
    return n;
}

static int lift(void *ctx, IrBlock *b, uint64_t pc) {
    X86LiftSource source = {ctx, fetch};
    X86LiftOptions options = {0};
    ++lifted;
    return x86_lift_block(b, pc, &source, &options);
}

static const IrCacheHost host = {NULL, &x86_ir_guest, fetch, NULL, lift, NULL, NULL, 0, NULL};

static int can_write(void *ctx, uint64_t pc, size_t len) {
    (void)ctx;
    (void)len;
    return pc == BASE + STRIDE;
}

static uint64_t block(unsigned i) { return BASE + (uint64_t)i * STRIDE; }

int main(void) {
    memset(code, 0xc3, sizeof code); // RET everywhere: a block of one instruction at each address

    // The live compiler may reuse the interpreter's IR only within the
    // original read-only mapping. A probe never lifts or replaces a block.
    IrCache probe;
    CHECK_EQ(ir_cache_init(&probe, 8, 0), 0);
    _Atomic uint64_t generation = 1;
    IrCacheHost h = {code, &x86_ir_guest, fetch, NULL, lift, &generation, can_write, 7, NULL};
    CHECK(ir_cache_readonly(&probe, &h, BASE) == NULL);
    const IrInterpCode *original = ir_cache_block(&probe, &h, BASE);
    CHECK(original && ir_cache_readonly(&probe, &h, BASE) == original->block);
    h.owner++;
    CHECK(ir_cache_readonly(&probe, &h, BASE) == NULL);
    h.owner--;
    ++generation;
    CHECK(ir_cache_readonly(&probe, &h, BASE) == NULL);
    CHECK(ir_cache_block(&probe, &h, BASE) == original);
    CHECK(ir_cache_readonly(&probe, &h, BASE) == original->block);
    CHECK(ir_cache_block(&probe, &h, BASE + STRIDE) != NULL);
    CHECK(ir_cache_readonly(&probe, &h, BASE + STRIDE) == NULL);
    CHECK_EQ(probe.lifts, 2);
    ir_cache_destroy(&probe);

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
    // Two askers of one cache: the second uses the first one's blocks where its code is the same,
    // and lifts its own where it is not; the first then finds the second's and lifts again.
    IrCache shared;
    CHECK_EQ(ir_cache_init(&shared, 14, 0), 0);
    memcpy(other, code, sizeof other);
    other[5 * STRIDE] = 0x90; // NOP, then RET: another block at the sixth address
    const IrCacheHost first = {code, &x86_ir_guest, fetch, NULL, lift, NULL, NULL, 1, NULL};
    const IrCacheHost second = {other, &x86_ir_guest, fetch, NULL, lift, NULL, NULL, 2, NULL};
    for (unsigned i = 0; i < 8; ++i) CHECK(ir_cache_block(&shared, &first, block(i)) != NULL);
    lifted = 0;
    for (unsigned i = 0; i < 8; ++i) CHECK(ir_cache_block(&shared, &second, block(i)) != NULL);
    CHECK_EQ(lifted, 1);
    const IrInterpCode *mine = ir_cache_block(&shared, &second, block(5));
    CHECK_EQ(mine->block->ninsns, 2);
    lifted = 0;
    CHECK_EQ(ir_cache_block(&shared, &first, block(5))->block->ninsns, 1);
    CHECK(ir_cache_block(&shared, &first, block(4)) != NULL);
    CHECK_EQ(lifted, 1);
    ir_cache_destroy(&shared);

    // Links. Two caches as alike as can be (two workers' of vmia-mt.wasm, which a thread moves
    // between): the same count of blocks let go of, the same asker, mappings and mode. A link made
    // to a block of one must not survive a step from the other, whose blocks are not the ones it
    // leads into: the first cache may free them while the thread runs on the second.
    static IrInterp in; // 40 KiB: not on the stack
    ir_interp_init(&in);
    IrCache one, two;
    CHECK_EQ(ir_cache_init(&one, 8, 0), 0);
    CHECK_EQ(ir_cache_init(&two, 8, 0), 0);
    const IrInterpCode *a = ir_cache_block(&one, &host, block(1));
    CHECK(a != NULL);
    ir_cache_links(&in, &one, 5, 9, 0);
    ir_interp_link(&in, block(1), a);
    CHECK(ir_interp_linked(&in, block(1), a));
    ir_cache_links(&in, &one, 5, 9, 0); // nothing changed: the link stays
    CHECK(ir_interp_linked(&in, block(1), a));
    CHECK_EQ(one.aged, two.aged);
    ir_cache_links(&in, &two, 5, 9, 0); // the other cache
    CHECK(!ir_interp_linked(&in, block(1), a));
    CHECK_EQ(in.links[(block(1) ^ (block(1) >> 12)) & (IR_INTERP_LINKS - 1)].code, NULL);
    // Each part of the key on its own: another asker, other mappings, another mode, blocks let go.
    for (int part = 0; part < 4; ++part) {
        ir_cache_links(&in, &one, 5, 9, 0);
        ir_interp_link(&in, block(1), a);
        if (part == 0) ir_cache_links(&in, &one, 6, 9, 0);
        if (part == 1) ir_cache_links(&in, &one, 5, 10, 0);
        if (part == 2) ir_cache_links(&in, &one, 5, 9, 1);
        if (part == 3) {
            ++one.aged; // as drop_blocks does when blocks go
            ir_cache_links(&in, &one, 5, 9, 0);
        }
        CHECK(!ir_interp_linked(&in, block(1), a));
    }
    // ir_interp_invalidate: the links go at the next ir_cache_links, whatever its key.
    ir_cache_links(&in, &one, 5, 9, 0);
    ir_interp_link(&in, block(1), a);
    ir_interp_invalidate(&in);
    ir_cache_links(&in, &one, 5, 9, 0);
    CHECK(!ir_interp_linked(&in, block(1), a));
    // A block lifted again in its place (another asker's code there): the link is not followed.
    ir_interp_link(&in, block(1), a);
    uint64_t stamp = a->stamp;
    memcpy(other, code, sizeof other);
    other[STRIDE] = 0x90;
    const IrCacheHost elsewhere = {other, &x86_ir_guest, fetch, NULL, lift, NULL, NULL, 3, NULL};
    CHECK(ir_cache_block(&one, &elsewhere, block(1)) == a);
    CHECK(a->stamp != stamp);
    CHECK(!ir_interp_linked(&in, block(1), a));
    // A link is 16 bytes on every host (no copy of the address: the block has it).
    CHECK_EQ(sizeof(IrInterpLink), 16);
    ir_interp_destroy(&in);
    ir_cache_destroy(&one);
    ir_cache_destroy(&two);

    printf("%zu bytes a block; a budget of %zu kept the hot block\n", per_block, budget);
    return 0;
}
