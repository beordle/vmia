// The AArch64 engine itself (engine/shadow/aarch64.c with engine/shadow/watch.c), end to end on an
// aarch64 CPU (run.sh runs it under qemu-aarch64): guest code that patches other guest code, with
// and without saying so (IC IVAU, completed by a DSB), on the host engine_host.h provides: guest
// memory at the same addresses on the host, a second, always writable view of it for replayed
// stores, and the write fault handler a worker has. Checked, each patched function's value as the
// guest calls it after the patch:
//
// - trust: a page whose every write the guest names is trusted after SHADOW_WATCH_TRUST of them;
//   its later patches take no fault and its code goes by the guest's word alone;
// - another thread calling a function that one thread patches, on the trusted page and on a page
//   still watched: it only ever runs a value that was written, and sees the last;
// - a guest that never says (no IC IVAU): its page stays watched, every patch faults and is seen;
// - the way back: on the trusted page, code changed without a word that the engine still keeps is
//   found at the next word for the page (the audit) and the page is watched again, for good.
//
// Prints what each phase cost the host: write faults, protection changes, translations.

#define ENGINE_TEST_NAME "engine_sync"
#include "engine_tier.h"
#include "engine_host.h"
#include "engine/shadow/watch.h"

enum { PAGE = FN_PAGE_SIZE, CODE_PAGES = 4, CODE_BYTES = CODE_PAGES * PAGE, ROUNDS = 64 };

// Guest code. Page 0: the patchers and the caller loop; page 1: F; page 2: H (patched without a
// word); page 3: nothing.
enum {
    PATCH_SAY = 0x000,   // str w1, [x2]; dc cvau, x2; dsb ish; ic ivau, x2; dsb ish; isb; blr x2; svc
    PATCH_SILENT = 0x040, // str w1, [x2]; blr x2; svc
    SAY_ONLY = 0x060,    // ic ivau, x3; dsb ish; isb; blr x2; svc
    CALLER = 0x080,      // calls x2 until it returns x3, every value in [x5, x3] (else brk)
    SAY_KEEPS = 0x0c0,   // cmp x1, x1; ic ivau, x2; ic ivau, x17; b.ne brk; svc
    F_OFFSET = PAGE,
    F_OTHER_LINE = PAGE + 0x800, // another 1 KiB unit of F's page
    H_OFFSET = 2 * PAGE,
};

static const uint32_t patch_say[] = {0xb9000041u, 0xd50b7b22u, 0xd5033b9fu, 0xd50b7522u,
                                     0xd5033b9fu, 0xd5033fdfu, 0xd63f0040u, 0xd4000001u};
static const uint32_t patch_silent[] = {0xb9000041u, 0xd63f0040u, 0xd4000001u};
static const uint32_t say_only[] = {0xd50b7523u, 0xd5033b9fu, 0xd5033fdfu, 0xd63f0040u, 0xd4000001u};
static const uint32_t caller[] = {
    0xd63f0040u, // blr x2
    0xeb03001fu, // cmp x0, x3
    0x540000c0u, // b.eq svc
    0xeb05001fu, // cmp x0, x5
    0x540000a3u, // b.lo brk
    0xeb03001fu, // cmp x0, x3
    0x54000068u, // b.hi brk
    0x17fffff9u, // b blr
    0xd4000001u, // svc #0
    0xd4200000u, // brk #0
};

static const uint32_t say_keeps[] = {0xeb01003fu, 0xd50b7522u, 0xd50b7531u, 0x54000041u, 0xd4000001u, 0xd4200000u};

// The engine's counts, from its statistics line.
typedef struct {
    uint64_t faults, protections, pages, trusts, distrusts, syncs;
} Counts;

static Counts counts(void) {
    char line[1024];
    lock();
    aarch64_shadow_format_stats(engine, line, sizeof(line));
    unlock();
    return (Counts){engine_stat(line, " rwx_write_faults="), engine_stat(line, " watch_protections="),
                    engine_stat(line, "pages="), engine_stat(line, " watch_trusts="),
                    engine_stat(line, " watch_distrusts="), engine_stat(line, " watch_syncs=")};
}

static void report(const char *phase, Counts before, unsigned patches) {
    Counts after = counts();
    printf("%-34s %3u patches: %3llu write faults, %3llu protection changes, %3llu translations, %llu syncs\n",
           phase, patches, (unsigned long long)(after.faults - before.faults),
           (unsigned long long)(after.protections - before.protections),
           (unsigned long long)(after.pages - before.pages), (unsigned long long)(after.syncs - before.syncs));
}

static GuestThread main_thread, other_thread;

typedef struct {
    uint64_t function;
    unsigned first, last;
} CallerArgs;

static void *call_until(void *argument) {
    CallerArgs *args = argument;
    uint64_t seen = run(&other_thread, (uintptr_t)code + CALLER, 0, args->function, args->last, args->first);
    CHECK_EQ(seen, args->last);
    return NULL;
}

// One thread patches `function` from `first` + 1 to `last` (saying so or not) while another calls
// it until it returns `last`.
static void race(uint64_t function, unsigned first, unsigned last, uint64_t patcher) {
    run(&main_thread, (uintptr_t)code + patcher, movz_w0(first), function, 0, 0);
    CallerArgs args = {function, first, last};
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, call_until, &args), 0);
    for (unsigned value = first + 1; value <= last; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + patcher, movz_w0(value), function, 0, 0), value);
    pthread_join(thread, NULL);
}

int main(void) {
    engine_tier_start();
    engine_host_map(CODE_BYTES);
    static GuestRegion region;
    region = (GuestRegion){.start = {(uintptr_t)code}, .size = CODE_BYTES, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    memcpy(code + PATCH_SAY, patch_say, sizeof(patch_say));
    memcpy(code + PATCH_SILENT, patch_silent, sizeof(patch_silent));
    memcpy(code + SAY_ONLY, say_only, sizeof(say_only));
    memcpy(code + CALLER, caller, sizeof(caller));
    memcpy(code + SAY_KEEPS, say_keeps, sizeof(say_keeps));
    uint32_t function[] = {movz_w0(0), RET};
    memcpy(code + F_OFFSET, function, sizeof(function));
    memcpy(code + H_OFFSET, function, sizeof(function));
    memcpy(code + F_OTHER_LINE, function, sizeof(function));
    engine_host_start(&region, 1);
    uint64_t f = (uintptr_t)code + F_OFFSET, h = (uintptr_t)code + H_OFFSET;

    // An IC IVAU keeps the flags and the registers its code borrows; what it names goes at the
    // thread's next way out (here its system call).
    main_thread.state.saved_x[15] = 0x1515, main_thread.state.saved_x[16] = 0x1616, main_thread.state.saved_x[17] = h;
    Counts before = counts();
    run(&main_thread, (uintptr_t)code + SAY_KEEPS, 0, f, 0, 0);
    CHECK_EQ(main_thread.state.saved_x[15], 0x1515);
    CHECK_EQ(main_thread.state.saved_x[16], 0x1616);
    CHECK_EQ(main_thread.state.saved_x[17], h);
    CHECK_EQ(counts().syncs, before.syncs + 1);
    CHECK_EQ(main_thread.state.sync_hi, 0);

    // Trust: every patch of F said. The first is before F's page is watched (no fault), the next
    // SHADOW_WATCH_TRUST fault and are said; after them, none faults.
    Counts start = counts();
    for (unsigned value = 1; value <= SHADOW_WATCH_TRUST + 1; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);
    report("said, until trusted", start, SHADOW_WATCH_TRUST + 1);
    Counts trusted = counts();
    for (unsigned value = 100; value < 100 + ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().faults, trusted.faults);
    report("said, trusted", trusted, ROUNDS);

    // Another thread calls F while it is patched, trusted.
    before = counts();
    race(f, 1000, 1000 + ROUNDS, PATCH_SAY);
    report("said, trusted, another thread", before, ROUNDS);

    // Never said: H's page stays watched, and every patch is seen.
    before = counts();
    for (unsigned value = 1; value <= ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(value), h, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);
    report("never said, watched", before, ROUNDS);
    before = counts();
    race(h, 2000, 2000 + ROUNDS, PATCH_SILENT);
    report("never said, watched, another thread", before, ROUNDS);

    // The way back: F changed without a word on its trusted page. Whatever F runs meanwhile (the
    // old code may, as on hardware), once the guest names other code of the page and the page is
    // due for an audit, the change is found, the page is watched again, and F is the new one.
    // The audit checks the code the engine keeps (watch.h, "Trust"), and the engine may drop F's
    // at any lookup or way out, with the sparse bank it is in (aarch64.c, retire_sparse_banks):
    // then the change has nothing to be found in, F is translated anew from its new bytes, and the
    // page stays trusted. How the threads of the races above filled the banks decides whether that
    // happens, so the test runs F first (kept, or translated again) and tries again, a few times,
    // until a change is found; every word still makes F the new one.
    enum { WAY_BACK_TRIES = 8 };
    unsigned current = 1000 + ROUNDS, tries = 0;
    while (tries < WAY_BACK_TRIES && !counts().distrusts) {
        unsigned value = 7 + tries++;
        CHECK_EQ(run(&main_thread, (uintptr_t)code + CALLER, 0, f, current, current), current);
        uint64_t ran = run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(value), f, 0, 0);
        CHECK(ran == current || ran == value);
        usleep((useconds_t)(2 * SHADOW_WATCH_AUDIT_NS / 1000));
        CHECK_EQ(run(&main_thread, (uintptr_t)code + SAY_ONLY, 0, f, (uintptr_t)code + F_OTHER_LINE, 0), value);
        current = value;
    }
    CHECK_EQ(counts().distrusts, 1);
    printf("%-34s %u tries\n", "way back, found", tries);
    before = counts();
    for (unsigned value = 1; value <= ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(value), f, 0, 0), value);
    CHECK(counts().faults - before.faults >= ROUNDS - 1);
    report("distrusted, never said, watched", before, ROUNDS);
    for (unsigned value = 1; value <= 2 * SHADOW_WATCH_TRUST; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);

    char line[1024];
    aarch64_shadow_format_stats(engine, line, sizeof(line));
    printf("%s\n", line);
    return check_result();
}
