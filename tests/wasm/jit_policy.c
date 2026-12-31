// Exercise the worker's actual hotness policy without depending on CPU speed or a JIT engine.
#include "worker/wasm_aot_rt.h"
#include <assert.h>
#include <string.h>

static unsigned reads;
static size_t read_span(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    unsigned char *code = ctx;
    ++reads;
    if (pc >= 4104) return 0;
    size_t n = 4104 - pc < max ? 4104 - pc : max;
    memcpy(out, code + pc, n);
    return n;
}

static void check_decode(void) {
    unsigned char code[4104], bytes[15];
    for (unsigned i = 0; i < sizeof code; ++i) code[i] = (unsigned char)i;
    IrCodeCopy copy; // a line is read once, and stays as it was read
    ir_code_copy_start(&copy, code, read_span, NULL);
    for (unsigned i = 0; i < 100; i += 3) {
        assert(ir_code_fetch(&copy, i, bytes, 15) == 15);
        assert(!memcmp(bytes, code + i, 15));
    }
    assert(reads == 2);
    code[32] ^= 0xff;
    assert(ir_code_fetch(&copy, 32, bytes, 15) == 15 && bytes[0] == 32 && reads == 2);
    code[32] ^= 0xff;
    assert(ir_code_fetch(&copy, 4080, bytes, 15) == 15);
    assert(ir_code_fetch(&copy, 4094, bytes, 15) == 10); // what there is of the next page
    assert(!memcmp(bytes, code + 4094, 10));
    assert(ir_code_fetch(&copy, 4096, bytes, 15) == 8);
    assert(ir_code_fetch(&copy, 4104, bytes, 15) == 0);
    for (unsigned i = 0; copy.count < IR_CODE_LINES; ++i) assert(ir_code_fetch(&copy, i * 64, bytes, 1) == 1);
    assert(ir_code_fetch(&copy, 8192, bytes, 1) == 0); // no room: as code that is not there
    assert(ir_code_fetch(&copy, 32, bytes, 15) == 15 && !memcmp(bytes, code + 32, 15));

    WasmCachePressure pressure = {.least = WASM_CACHE_MIN, .most = WASM_CACHE_MAX};
    size_t budget = WASM_CACHE_MIN;
    for (unsigned i = 0; i < 8192; ++i)
        budget = wasm_cache_budget(&pressure, budget, 1, i * 16, 0);
    assert(budget == WASM_CACHE_MIN); // a scan never earns more space
    for (unsigned i = 0; i < 32768; ++i)
        budget = wasm_cache_budget(&pressure, budget, 1, (i % 1024) * 16, 0);
    assert(budget == WASM_CACHE_MAX);
    assert(wasm_cache_budget(&pressure, budget, 1, 0, 1) == WASM_CACHE_MIN);
    WasmCachePressure helper = {.least = WASM_HELPER_CACHE_MIN, .most = WASM_HELPER_CACHE_MAX};
    budget = WASM_HELPER_CACHE_MIN;
    for (unsigned i = 0; i < 65536; ++i) budget = wasm_cache_budget(&helper, budget, 1, (i % 1024) * 16, 0);
    assert(budget == WASM_HELPER_CACHE_MAX); // a helper's grows as the first worker's, in its own bounds
    assert(wasm_cache_budget(&helper, budget, 1, 0, 1) == WASM_HELPER_CACHE_MIN);
}

int main(void) {
    check_decode();
    WasmAotHitTable hits = {0};
    WasmAotLiveState state = {0};
    // The last jump is taken even if the next block was not linked or fuel expired.
    uint64_t path[] = {0x1000, 0x1040, 0x1000};
    IrExit exit = {.kind = IR_EXIT_JUMP, .pc = 0x1080};
    wasm_aot_record_path(&hits, 1, path, 3, &exit);
    assert(wasm_aot_taken(&hits, 1, 0x1000, 0x1040));
    assert(wasm_aot_taken(&hits, 1, 0x1040, 0x1000));
    assert(wasm_aot_taken(&hits, 1, 0x1000, 0x1080));
    assert(!wasm_aot_taken(&hits, 1, 0x1040, 0x1080));
    assert(!wasm_aot_taken(&hits, 2, 0x1000, 0x1040));
    assert(wasm_aot_follow(&state, &hits, 1, 0x1040, 0x1080, 0));
    state.compiled_blocks = WASM_AOT_JIT_INITIAL_BLOCKS;
    assert(!wasm_aot_follow(&state, &hits, 1, 0x1040, 0x1080, 0));
    assert(wasm_aot_follow(&state, &hits, 1, 0x1000, 0x1080, 0));
    state.compiled_blocks = 0;
    exit.kind = IR_EXIT_FAULT;
    exit.pc = 0x2000;
    wasm_aot_record_path(&hits, 1, path, 3, &exit);
    assert(!wasm_aot_taken(&hits, 1, 0x1000, 0x2000));

    assert(wasm_aot_batch_limit(&state) == WASM_AOT_BFS_MAX);
    state.compiled_blocks = WASM_AOT_SUPER_MAX_BLOCKS;
    assert(wasm_aot_batch_limit(&state) == WASM_AOT_BFS_LARGE);
    state.compiled_blocks = 0;
    // A small hot loop can still compile before the initial budget is consumed.
    for (unsigned i = 0; i < 15; ++i)
        assert(wasm_aot_visit(&state, &hits, 1, 0x8000, 0, 1, 0) == WASM_JIT_WAIT);
    assert(wasm_aot_visit(&state, &hits, 1, 0x8000, 0, 1, 0) == WASM_JIT_COMPILE);
    state.compiled_blocks = WASM_AOT_JIT_INITIAL_BLOCKS;
    // Short-lived code stays interpreted. Changing phase must not lose a compilation or a flush.
    for (unsigned i = 0; i < 255; ++i)
        assert(wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    state.interpreted = WASM_AOT_JIT_WARM - 1;
    assert(wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_COMPILE);
    for (unsigned i = 0; i < 63; ++i)
        assert(wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    state.interpreted = WASM_AOT_JIT_STEADY - 1;
    assert(wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_FLUSH);
    assert(wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    // Still interpreted: asked for again each time the count has doubled, and not in between.
    unsigned asked = 0, visits = 0;
    for (uint32_t score = 512; score < (1u << 20); score += 16, ++visits)
        asked += wasm_aot_visit(&state, &hits, 1, 0x4000, 0, 1, 0) == WASM_JIT_FLUSH;
    assert(asked == 11 && visits > 60000);

    // Asked for where the queue to worker 0 was full: the next visit asks again, not the next doubling.
    static WasmAotHitTable full;
    WasmAotLiveState warm = {.interpreted = WASM_AOT_JIT_STEADY};
    for (unsigned i = 0; i < 15; ++i) assert(wasm_aot_visit(&warm, &full, 1, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    for (unsigned i = 0; i < 3; ++i) {
        assert(wasm_aot_visit(&warm, &full, 1, 0x4000, 0, 1, 0) == WASM_JIT_COMPILE);
        wasm_aot_hit_unasked(&full, 1, 0x4000, 0);
    }
    while (wasm_aot_visit(&warm, &full, 1, 0x4000, 0, 1, 0) != WASM_JIT_FLUSH) {}
    wasm_aot_hit_unasked(&full, 1, 0x4000, 0);
    assert(wasm_aot_visit(&warm, &full, 1, 0x4000, 0, 1, 0) == WASM_JIT_FLUSH);
    wasm_aot_hit_unasked(&full, 1, 0x123456, 0); // of a block that is not counted: nothing

    // Blocks an image has whose module is on its way, and the others: neither spends the other's number.
    static WasmAotHitTable apart;
    WasmAotLiveState waited = {.compiled_blocks = WASM_AOT_JIT_INITIAL_BLOCKS, .awaited_blocks = WASM_AOT_JIT_INITIAL_BLOCKS};
    assert(!wasm_aot_starting(&waited, 1) && wasm_aot_starting(&waited, 0));
    for (unsigned i = 0; i < 15; ++i) assert(wasm_aot_visit(&waited, &apart, 1, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    assert(wasm_aot_visit(&waited, &apart, 1, 0x4000, 0, 1, 0) == WASM_JIT_COMPILE);
    for (unsigned i = 0; i < 255; ++i) assert(wasm_aot_visit(&waited, &apart, 1, 0x8000, 0, 1, 1) == WASM_JIT_WAIT);
    assert(wasm_aot_visit(&waited, &apart, 1, 0x8000, 0, 1, 1) == WASM_JIT_COMPILE);
    assert(wasm_aot_follow(&waited, &apart, 1, 0x1000, 0x1040, 0) && !wasm_aot_follow(&waited, &apart, 1, 0x1000, 0x1040, 1));
    waited.compiled_blocks += WASM_AOT_JIT_INITIAL_BLOCKS;
    assert(!wasm_aot_starting(&waited, 0));
    waited.awaited_blocks = 0;
    assert(wasm_aot_starting(&waited, 1));

    // A new mapping at the same PC starts afresh even if only the allocation generation changed.
    uint64_t serial = 1 ^ (UINT64_C(1) << 24);
    for (unsigned i = 0; i < 15; ++i)
        assert(wasm_aot_visit(&state, &hits, serial, 0x4000, 0, 1, 0) == WASM_JIT_WAIT);
    assert(wasm_aot_visit(&state, &hits, serial, 0x4000, 0, 1, 0) == WASM_JIT_COMPILE);

    // Two blocks that take turns, where all four places they may have are of blocks run before: both
    // are asked for, in as many visits as their counts take. A compiled block gives its place back.
    static WasmAotHitTable crowded;
    WasmAotLiveState steady = {.interpreted = WASM_AOT_JIT_STEADY};
    const uint64_t a = 0x40, b = 0x41; // neighbours: of their five places, a's four hold others' counts
    for (uint32_t k = 0; k < 5; ++k)
        atomic_store(&crowded.pc[(0x40 ^ 9) + k], k + 1), atomic_store(&crowded.cnt[(0x40 ^ 9) + k], 600 + k);
    unsigned asked_a = 0, asked_b = 0;
    for (unsigned i = 0; i < 80; ++i) {
        asked_a += wasm_aot_visit(&steady, &crowded, 9, a, 0, 1, 0) != WASM_JIT_WAIT;
        asked_b += wasm_aot_visit(&steady, &crowded, 9, b, 0, 1, 0) != WASM_JIT_WAIT;
    }
    assert(asked_a && asked_b);
    uint32_t place = wasm_aot_hit(&crowded, 9, a, 0);
    assert(crowded.pc[place] == wasm_aot_hit_key(9, a));
    wasm_aot_hit_done(&crowded, 9, a, 0);
    assert(!crowded.pc[place] && !crowded.cnt[place]);
    wasm_aot_hit_done(&crowded, 9, 0x123456, 0); // of a block that is not counted: nothing
    return 0;
}
