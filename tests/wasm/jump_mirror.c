// The jump table a process's helper workers read (WasmAotJumps.mt_entries, refactor/39-aot.md section
// 10.21): how it follows the process's own, and after the blocks it names are gone. The two tables do not have the same free cells, so a block
// may be named in one alone; whatever clears one of its blocks must find it there: compiled code that
// follows a name left behind calls a function that is another's by then, or none.
//
// The several-worker half of worker/wasm_aot_rt.c on the machine that runs the test, on one thread:
// nothing here waits, and no memory grows.
#define __wasm_atomics__ 1
static inline int no_wait(int *word, int seen, long long ns) { return (void)word, (void)seen, (void)ns, 0; }
static inline int no_notify(int *word, unsigned count) { return (void)word, (void)count, 0; }
static inline unsigned long no_memory(int which) { return (void)which, 0; }
static inline unsigned long no_growth(int which, unsigned long pages) { return (void)which, (void)pages, 0; }
#define __builtin_wasm_memory_size no_memory
#define __builtin_wasm_memory_grow no_growth
#define __builtin_wasm_memory_atomic_wait32 no_wait
#define __builtin_wasm_memory_atomic_notify no_notify
#include "worker/wasm_aot_rt.c"
_Atomic uint32_t host_wasm_pages; // host/wasm/linear_memory.c's

#include <assert.h>
#include <stdio.h>

enum { AHEAD = 0x40000, LIVE = 0x80000, STEP = 0x1000 };

static int quiesced;
static void quiesce(void) { ++quiesced; }

// What the live JIT makes goes where the other workers look once they have its module, block by block:
// nobody is kept out of compiled code for it, but for a table of another size.
static void check_follows(void) {
    static WasmAotGlobalCache cache;
    static WasmAotJumps jumps, other;
    wasm_aot_live_init(&cache, 0, NULL);
    cache.live.mt_quiesce_begin = quiesce;
    wasm_aot_jumps_attach(&jumps, &cache);
    wasm_aot_jumps_attach(&other, &cache);
    uint32_t masks = 0, mask = 0;
    enum { BLOCKS = 6000 };
    for (uint32_t i = 0; i < BLOCKS; ++i) {
        const uint64_t pc = LIVE + i * 16u;
        atomic_store(&cache.live.mt_gen, i + 1);
        assert(wasm_aot_jumps_install(&jumps, &pc, 1, 1 + i, NULL));
        if (i) wasm_aot_live_sync_mt(&cache, i); // all but the last
        assert(!wasm_aot_jumps_lookup_mt(&jumps, pc));
        assert(!i || wasm_aot_jumps_lookup_mt(&jumps, pc - 16) == i);
        masks += jumps.mask != mask, mask = jumps.mask;
    }
    wasm_aot_live_sync_mt(&cache, BLOCKS);
    for (uint32_t i = 0; i < BLOCKS; ++i) assert(wasm_aot_jumps_lookup_mt(&jumps, LIVE + i * 16u) == 1 + i);
    assert(quiesced < (int)masks + 8); // cells for one more that the two tables do not share
    // Made again in one module with others: the same blocks, other functions.
    const uint64_t both[] = {LIVE, LIVE + 16};
    const int before = quiesced;
    atomic_store(&cache.live.mt_gen, BLOCKS + 1);
    assert(wasm_aot_jumps_install(&jumps, both, 2, 9000, NULL));
    wasm_aot_live_sync_mt(&cache, BLOCKS);
    assert(wasm_aot_jumps_lookup_mt(&jumps, LIVE) == 1);
    wasm_aot_live_sync_mt(&cache, BLOCKS + 1);
    assert(wasm_aot_jumps_lookup_mt(&jumps, LIVE) == 9000 && wasm_aot_jumps_lookup_mt(&jumps, LIVE + 16) == 9001);
    // Another process with the same code, as after a fork.
    wasm_aot_jumps_clone(&other, &jumps);
    wasm_aot_live_sync_mt(&cache, BLOCKS + 1);
    assert(wasm_aot_jumps_lookup_mt(&other, LIVE + 32) == 3 && quiesced == before);
    // Worker 0's image blocks go to both tables at once.
    wasm_aot_jumps_name_ahead(&jumps, AHEAD, 7, 0);
    assert(wasm_aot_jumps_lookup(&jumps, AHEAD) == 7 && wasm_aot_jumps_lookup_mt(&jumps, AHEAD) == 7 && quiesced == before);
    wasm_aot_jumps_destroy(&other);
    wasm_aot_jumps_destroy(&jumps);
}

int main(void) {
    check_follows();
    static WasmAotGlobalCache cache;
    static WasmAotJumps jumps;
    _Atomic uint32_t generation = 1;
    wasm_aot_live_init(&cache, 0, NULL);
    wasm_aot_jumps_attach(&jumps, &cache);
    for (int by_range = 0; by_range < 2; ++by_range) {
        for (uint32_t round = 0; round < 8; ++round) {
            // A block the live JIT made makes the mirror again, with cells that never had a block where
            // the process's table remembers one.
            uint64_t live = LIVE + (uint64_t)(by_range * 8 + (int)round) * STEP;
            assert(wasm_aot_jumps_install(&jumps, &live, 1, 100 + round, NULL));
            wasm_aot_live_sync_mt(&cache, 1);
            assert(wasm_aot_jumps_lookup_mt(&jumps, live) == 100 + round);

            const uint32_t as_of = atomic_load(&generation);
            wasm_aot_jumps_name_ahead_mt(&jumps, AHEAD, 7 + round, 0, &generation, as_of);
            assert(wasm_aot_jumps_lookup_mt(&jumps, AHEAD) == 7 + round);

            // The image goes, or what is mapped there changes.
            if (by_range) wasm_aot_jumps_invalidate_range(&jumps, AHEAD, STEP);
            else {
                atomic_fetch_add(&generation, 1);
                wasm_aot_jumps_forget_ahead(&jumps);
                assert(wasm_aot_jumps_lookup_mt(&jumps, live) == 100 + round);
            }
            assert(!wasm_aot_jumps_lookup(&jumps, AHEAD));
            assert(!wasm_aot_jumps_lookup_mt(&jumps, AHEAD));
            // Who looked it up before that comes too late.
            if (!by_range) {
                wasm_aot_jumps_name_ahead_mt(&jumps, AHEAD, 7 + round, 0, &generation, as_of);
                assert(!wasm_aot_jumps_lookup_mt(&jumps, AHEAD));
            }
        }
    }
    puts("jump_mirror: ok");
    return 0;
}
