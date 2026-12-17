// The AArch64 engine's return stack (arch/aarch64/shadow_emit.c, "The return stack") against the
// reclaiming of code banks (engine/shadow/aarch64.c, collect_banks), end to end on an aarch64 CPU
// (run.sh runs it under qemu-aarch64), on the host engine_host.h provides. The order that
// engine_threads hits only now and then (refactor/90-known-defects.md), made every time:
//
// 1. thread T runs new code of a page the guest can write (unit T0, its translation in the current
//    bank of such code), says it is ready, and spins on a flag in guest memory;
// 2. the main thread translates FILL units of the same kind, so that T0's bank is no longer the
//    current one;
// 3. it drops the translations of all that code, as a change of guest memory does: T0's bank holds
//    nothing live and is retired, and the engine empties the return stack of every thread that runs
//    translated code (T's) before it lets go of its lock. T still runs T0's old translation, which
//    its pinned epoch keeps;
// 4. the flag: T calls F with BLR, which pushes the host address of T0's old translation after the
//    call on T's return stack (after it was emptied), and F has no translation: T goes to the
//    engine, which looks F up for a thread that leaves its code for good (it runs code of the
//    current epoch from then on), and with nothing to hold it the retired bank is reclaimed;
// 5. F returns. T must not return through what it pushed in 4, into memory that is gone (before
//    the fix: "fault at" an address of the reclaimed bank).
//
// Checked: F's value as T's code returns it, and that a bank was reclaimed while T ran.

#define ENGINE_TEST_NAME "engine_return_stack"
#include "engine_host.h"

#include <stdatomic.h>

enum {
    PAGE = FN_PAGE_SIZE,
    UNIT = FN_CODE_SIZE,
    // Units of writable code whose translations fill more than a bank of such code (JIT_BANK_BYTES,
    // a MiB): each translates 255 adds and a svc.
    FILL = 2048,
    // Region W (guest code it can write): T0, F, then the fill; region D (data): the flag, ready.
    T0_UNIT = 0,
    F_UNIT = 1,
    W_UNITS = 2 + FILL,
    W_BYTES = (W_UNITS * UNIT + PAGE - 1) / PAGE * PAGE,
    D_BYTES = PAGE,
    F_VALUE = 42,
};

static uint64_t region_w, region_d;
static uint64_t unit_at(unsigned u) { return region_w + (uint64_t)u * UNIT; }

// T0, with x4 the flags (word 0: go, word 1: ready), x5 = 1 and x9 = F.
static const uint32_t t0_code[] = {
    0xb9000485u, // str w5, [x4, #4]     ready
    0xb9400083u, // ldr w3, [x4]         go?
    0x34ffffe3u, // cbz w3, .-4
    0xd63f0120u, // blr x9               F
    0xd4000001u, // svc #0               x0 = F's
};

static GuestThread t_thread, filler;
static _Atomic uint64_t t_result;

static void *run_t(void *unused) {
    (void)unused;
    atomic_store(&t_result, run(&t_thread, unit_at(T0_UNIT), 0, 0, 0, 1));
    lock();
    aarch64_shadow_thread_exit(&t_thread.state);
    unlock();
    return NULL;
}

// What a worker's guest writes, through the always writable view.
static void store_flag(unsigned word, uint32_t value) {
    __atomic_store_n((uint32_t *)(alias + (region_d - (uintptr_t)code)) + word, value, __ATOMIC_RELEASE);
}
static uint32_t load_flag(unsigned word) {
    return __atomic_load_n((uint32_t *)(uintptr_t)region_d + word, __ATOMIC_ACQUIRE);
}

int main(void) {
    engine_host_map(W_BYTES + D_BYTES);
    region_w = (uintptr_t)code;
    region_d = region_w + W_BYTES;
    memcpy((void *)(uintptr_t)unit_at(T0_UNIT), t0_code, sizeof(t0_code));
    uint32_t f_code[] = {movz_w0(F_VALUE), RET};
    memcpy((void *)(uintptr_t)unit_at(F_UNIT), f_code, sizeof(f_code));
    for (unsigned k = 0; k < FILL; ++k) {
        uint32_t *unit = (uint32_t *)(uintptr_t)unit_at(2 + k);
        for (unsigned i = 0; i + 1 < UNIT / 4; ++i) unit[i] = 0x91000400u; // add x0, x0, #1
        unit[UNIT / 4 - 1] = 0xd4000001u;                                  // svc #0
    }
    static GuestRegion regions[2];
    regions[0] = (GuestRegion){.start = {region_w}, .size = W_BYTES, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    regions[1] = (GuestRegion){.start = {region_d}, .size = D_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    engine_host_start(regions, 2);

    // 1. T's x4 the flags, x5 1, x9 F (run() sets x1..x3 and x5; x4 and x9 here).
    t_thread.state.saved_x[4] = region_d;
    t_thread.state.saved_x[9] = unit_at(F_UNIT);
    pthread_t t;
    CHECK_EQ(pthread_create(&t, NULL, run_t, NULL), 0);
    while (!load_flag(1)) usleep(1000);

    // 2. More writable code than a bank holds, translated for another thread.
    for (unsigned k = 0; k < FILL; ++k) {
        filler.state.saved_x[0] = 0;
        CHECK_EQ(run(&filler, unit_at(2 + k), 0, 0, 0, 0), UNIT / 4 - 1);
    }
    lock();
    aarch64_shadow_thread_exit(&filler.state);
    unlock();
    char before[1024];
    lock();
    aarch64_shadow_format_stats(engine, before, sizeof(before));
    unlock();

    // 3. All of it dropped, while T runs T0's translation.
    lock();
    aarch64_shadow_invalidate(engine, region_w, W_BYTES);
    unlock();

    // 4, 5.
    store_flag(0, 1);
    pthread_join(t, NULL);
    CHECK_EQ(atomic_load(&t_result), F_VALUE);

    char after[1024];
    lock();
    aarch64_shadow_format_stats(engine, after, sizeof(after));
    unlock();
    printf("%s\n", after);
    // The order above happened: T0's bank went while T ran.
    CHECK(engine_stat(after, " reclaimed_banks=") > engine_stat(before, " reclaimed_banks="));
    return check_result();
}
