// The jump table a process's helper workers read (WasmAotJumps.mt_entries, refactor/39-aot.md section
// 10.21) after the blocks it names are gone. The two tables do not have the same free cells, so a block
// may be named in one alone; whatever clears one of its blocks must find it there: compiled code that
// follows a name left behind calls a function that is another's by then, or none.
//
// The several-worker half of worker/wasm_aot_rt.c on the machine that runs the test, on one thread:
// nothing here waits.
#define __wasm_atomics__ 1
static inline int no_wait(int *word, int seen, long long ns) { return (void)word, (void)seen, (void)ns, 0; }
static inline int no_notify(int *word, unsigned count) { return (void)word, (void)count, 0; }
#define __builtin_wasm_memory_atomic_wait32 no_wait
#define __builtin_wasm_memory_atomic_notify no_notify
#include "worker/wasm_aot_rt.c"

#include <assert.h>
#include <stdio.h>

enum { AHEAD = 0x40000, LIVE = 0x80000, STEP = 0x1000 };

int main(void) {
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
