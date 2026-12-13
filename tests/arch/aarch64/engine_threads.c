// The AArch64 engine with threads that translate at once (engine/shadow/aarch64.c, "Translating
// outside the lock"), end to end on an aarch64 CPU (run.sh runs it under qemu-aarch64), on the host
// engine_host.h provides. RUNNERS threads run the same new code at once, each from another start,
// while one thread patches code they run (with IC IVAU and without) and another drops the
// translations of the rest again and again, as a change of guest memory does:
//
// - code the guest cannot change (region A): RUNNERS threads call FUNCTIONS functions, one per
//   1 KiB unit, through BLR, and a chain of CHAIN units linked by direct branches, each of which
//   calls a function of its own with BL; so units are translated by several threads at once, one
//   waits for another's translation of the same unit, direct branches and inline target sites are
//   linked and learned, with and without the engine's lock free;
// - code the guest can change (region B): PATCHED functions, one per unit, that the patching thread
//   rewrites while the runners call them, each one always returning its index in its low ten bits;
// - the dropping thread drops all of region A's translations every DROP_US, so that translations
//   under way go stale and are made again, and links are undone and made again.
//
// Checked: every run's sum of what it called, every patch's value as the patcher calls it after.
// Prints the engine's counts: translations, waits for another thread's, translations made again,
// lookups without the lock.

#define ENGINE_TEST_NAME "engine_threads"
#include "engine_tier.h"
#include "engine_host.h"

#include <stdatomic.h>

enum {
    PAGE = FN_PAGE_SIZE,
    UNIT = FN_CODE_SIZE,
    RUNNERS = 4,
    FUNCTIONS = 192,
    CHAIN = 32,
    PATCHED = 64,
    ROUNDS = 12,
    DROP_US = 3000,
    // Region A: unit 0 holds the callers and patchers, then the functions, then the chain.
    A_UNITS = 1 + FUNCTIONS + CHAIN,
    A_BYTES = (A_UNITS * UNIT + PAGE - 1) / PAGE * PAGE,
    B_BYTES = (PATCHED * UNIT + PAGE - 1) / PAGE * PAGE,
    CALLS = FUNCTIONS + PATCHED,
};

enum {
    LIST_CALLER = 0x000,  // calls the x2 functions listed at x1, x0 = the sum of their low ten bits
    CHAIN_CALLER = 0x040, // calls x2, the chain, with x11 = 0
    PATCH_SAY = 0x080,    // str w1, [x2]; dc cvau, x2; dsb ish; ic ivau, x2; dsb ish; isb; blr x2; svc
    PATCH_SILENT = 0x0c0, // str w1, [x2]; blr x2; svc
};

static const uint32_t list_caller[] = {
    0xd280000au, // movz x10, #0
    0xf8408429u, // ldr x9, [x1], #8
    0xd63f0120u, // blr x9
    0x92402400u, // and x0, x0, #1023
    0x8b00014au, // add x10, x10, x0
    0xf1000442u, // subs x2, x2, #1
    0x54ffff61u, // b.ne ldr
    0xaa0a03e0u, // mov x0, x10
    0xd4000001u, // svc #0
};
static const uint32_t chain_caller[] = {0xd280000bu, 0xd63f0040u, 0xd4000001u}; // movz x11, #0; blr x2; svc
static const uint32_t patch_say[] = {0xb9000041u, 0xd50b7b22u, 0xd5033b9fu, 0xd50b7522u,
                                     0xd5033b9fu, 0xd5033fdfu, 0xd63f0040u, 0xd4000001u};
static const uint32_t patch_silent[] = {0xb9000041u, 0xd63f0040u, 0xd4000001u};

static uint32_t branch(uint32_t opcode, uint64_t from, uint64_t to) {
    return opcode | ((uint32_t)(((int64_t)to - (int64_t)from) / 4) & 0x03ffffffu);
}

static uint64_t region_a, region_b;
static uint64_t function_at(unsigned i) { return region_a + (1 + i) * UNIT; }
static uint64_t chain_at(unsigned k) { return region_a + (1 + FUNCTIONS + k) * UNIT; }
static uint64_t patched_at(unsigned j) { return region_b + j * UNIT; }

// Function i: movz w0, #i; ret. Chain unit k: calls function k, adds what it returns to x11, and
// branches to unit k + 1; the last returns x11.
static void write_code_of_a(void) {
    unsigned char *a = (unsigned char *)(uintptr_t)region_a;
    memcpy(a + LIST_CALLER, list_caller, sizeof(list_caller));
    memcpy(a + CHAIN_CALLER, chain_caller, sizeof(chain_caller));
    memcpy(a + PATCH_SAY, patch_say, sizeof(patch_say));
    memcpy(a + PATCH_SILENT, patch_silent, sizeof(patch_silent));
    for (unsigned i = 0; i < FUNCTIONS; ++i) {
        uint32_t function[] = {movz_w0(i), RET};
        memcpy((void *)(uintptr_t)function_at(i), function, sizeof(function));
    }
    for (unsigned k = 0; k < CHAIN; ++k) {
        uint64_t at = chain_at(k);
        uint32_t unit[] = {
            0xf81f0ffeu,                                  // str x30, [sp, #-16]!
            branch(0x94000000u, at + 4, function_at(k)),  // bl function k
            0xf84107feu,                                  // ldr x30, [sp], #16
            0x8b00016bu,                                  // add x11, x11, x0
            k + 1 < CHAIN ? branch(0x14000000u, at + 16, chain_at(k + 1)) : 0xaa0b03e0u, // b next; mov x0, x11
            RET,
        };
        memcpy((void *)(uintptr_t)at, unit, sizeof(unit));
    }
}

static GuestThread runners[RUNNERS], patcher;
static uint64_t calls[RUNNERS][CALLS];
static atomic_int running = RUNNERS;
static const uint64_t list_sum = FUNCTIONS * (FUNCTIONS - 1) / 2 + PATCHED * (PATCHED - 1) / 2;
static const uint64_t chain_sum = CHAIN * (CHAIN - 1) / 2;

static void *run_new_code(void *argument) {
    unsigned index = (unsigned)(uintptr_t)argument;
    // Every runner calls all of them, from its own start.
    for (unsigned n = 0; n < CALLS; ++n) {
        unsigned at = (n + index * CALLS / RUNNERS) % CALLS;
        calls[index][n] = at < FUNCTIONS ? function_at(at) : patched_at(at - FUNCTIONS);
    }
    for (unsigned round = 0; round < ROUNDS; ++round) {
        CHECK_EQ(run(&runners[index], region_a + LIST_CALLER, (uintptr_t)calls[index], CALLS, 0, 0), list_sum);
        CHECK_EQ(run(&runners[index], region_a + CHAIN_CALLER, 0, chain_at(0), 0, 0), chain_sum);
    }
    lock();
    aarch64_shadow_thread_exit(&runners[index].state);
    unlock();
    atomic_fetch_sub(&running, 1);
    return NULL;
}

// Patches each function of region B again and again while the runners run, a page saying so, the
// next not: function j returns generation * 1024 + j.
static void *patch_code_of_b(void *unused) {
    (void)unused;
    unsigned patches = 0;
    for (unsigned generation = 1; atomic_load(&running); generation = generation % 63 + 1) {
        for (unsigned j = 0; j < PATCHED && atomic_load(&running); ++j) {
            unsigned value = generation * 1024 + j;
            uint64_t patch = (patched_at(j) - region_b) / PAGE % 2 ? PATCH_SILENT : PATCH_SAY;
            CHECK_EQ(run(&patcher, region_a + patch, movz_w0(value), patched_at(j), 0, 0), value);
            ++patches;
        }
    }
    printf("patches: %u\n", patches);
    return NULL;
}

int main(void) {
    engine_tier_start();
    engine_host_map(A_BYTES + B_BYTES);
    region_a = (uintptr_t)code;
    region_b = region_a + A_BYTES;
    write_code_of_a();
    for (unsigned j = 0; j < PATCHED; ++j) {
        uint32_t function[] = {movz_w0(j), RET};
        memcpy((void *)(uintptr_t)patched_at(j), function, sizeof(function));
    }
    static GuestRegion regions[2];
    regions[0] = (GuestRegion){.start = {region_a}, .size = A_BYTES, .permissions = GUEST_READ | GUEST_EXEC};
    regions[1] = (GuestRegion){.start = {region_b}, .size = B_BYTES, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    engine_host_start(regions, 2);

    pthread_t threads[RUNNERS], patching;
    CHECK_EQ(pthread_create(&patching, NULL, patch_code_of_b, NULL), 0);
    for (unsigned index = 0; index < RUNNERS; ++index)
        CHECK_EQ(pthread_create(&threads[index], NULL, run_new_code, (void *)(uintptr_t)index), 0);
    // The translations of region A go, as for a change of its memory, while the runners run.
    unsigned drops = 0;
    while (atomic_load(&running)) {
        usleep(DROP_US);
        lock();
        aarch64_shadow_invalidate(engine, region_a, A_BYTES);
        unlock();
        ++drops;
    }
    for (unsigned index = 0; index < RUNNERS; ++index) pthread_join(threads[index], NULL);
    pthread_join(patching, NULL);

    char line[1024];
    lock();
    aarch64_shadow_format_stats(engine, line, sizeof(line));
    unlock();
    printf("drops of region A: %u\n%s\n", drops, line);
    CHECK(engine_stat(line, "pages=") > A_UNITS);
    if (!ENGINE_THREADED) CHECK(engine_stat(line, " direct_patches=") > 0); // the translator's links
    return check_result();
}
