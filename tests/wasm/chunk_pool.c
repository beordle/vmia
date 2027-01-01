// When what was replaced beside running slices is let go of (runtime/host/wasm/slices.h), and that the
// chunk pool of vmia-mt.wasm waits for it (runtime/host/wasm/memory.c; refactor/34-wasm.md, section
// 4.0.2). tests/wasm/chunk_pool.sh builds it for wasm32 with atomics, as vmia-mt.wasm is, and runs it in
// Node, on one thread: a slice is what wasm_slice_begin and wasm_slice_end say, so each case is at the
// moment it is about every time. What it checks is the order of things, not the memory order between
// real workers.
//
// What each part is there to catch, were it written wrong:
//   grace        a list that goes while a slice of then runs, that waits for a later slice, or whose
//                `next` goes with it; loose calls not counted, or counted where the owner does not ask;
//                a worker that stopped holding things for good
//   replaced     a replaced chunk free at once, or never, by mprotect and by the lazy restore's last page
//                (guest_paged_set_lazy, which runs beside other threads of the process: under the
//                address space's read lock); the generation not changed after the window's change
//   forked       a chunk that another process holds too replaced: that one, alone with it, writes it in
//                place while a slice reads it
//   many         the first worker not woken; the pool growing by each replacement
#include "host/wasm/memory.c" // NOLINT(bugprone-suspicious-include): its static functions are tested

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

// What memory.c needs of the rest of the module, which no case here reaches but wasm_home_wanted.
static int wanted;
void wasm_home_wanted(void) { ++wanted; }
WasmObject *wasm_object_at(uintptr_t address) { return (void)address, NULL; }
void wasm_object_hold(WasmObject *object) { (void)object, abort(); }
void wasm_object_give(WasmObject *object) { (void)object, abort(); }
int nommu_space_init(NommuSpace *space, const NommuSpaceConfig *config, size_t page_size) {
    (void)space, (void)config, (void)page_size;
    abort();
}

enum { HELPER = 3, LATER = 5, READ = GUEST_WINDOW_PAGE_READ, RW = READ | GUEST_WINDOW_PAGE_WRITE };

static void check_grace(void) {
    WasmGrace g = {0};
    // Nothing runs: at once. Things are the owner's words.
    assert(!wasm_grace_waits(&g) && !wasm_grace_take(&g));
    assert(!wasm_grace_put(&g, 10) && wasm_grace_waits(&g));
    assert(wasm_grace_take(&g) == 10 && !wasm_grace_take(&g) && !wasm_grace_waits(&g));

    // A slice that ran then holds it; one that began after it does not, nor that worker's next one.
    wasm_slice_begin(HELPER);
    wasm_grace_put(&g, 10);
    assert(!wasm_grace_take(&g) && wasm_grace_waits(&g));
    wasm_slice_begin(LATER);
    assert(!wasm_grace_take(&g));
    wasm_slice_end(HELPER);
    wasm_slice_begin(HELPER);
    assert(wasm_grace_take(&g) == 10 && !wasm_grace_waits(&g));
    wasm_slice_end(HELPER);
    wasm_slice_end(LATER);

    // What comes while a list waits goes after it, and waits for what runs when that list goes: here
    // for a slice that began between the two.
    wasm_slice_begin(HELPER);
    assert(!wasm_grace_put(&g, 10));
    wasm_slice_begin(LATER);
    assert(!wasm_grace_put(&g, 20) && wasm_grace_put(&g, 30) == 20);
    assert(!wasm_grace_take(&g));
    wasm_slice_end(HELPER);
    assert(wasm_grace_take(&g) == 10);
    assert(!wasm_grace_take(&g) && wasm_grace_waits(&g));
    wasm_slice_end(LATER);
    assert(wasm_grace_take(&g) == 30 && !wasm_grace_waits(&g)); // and 20 after it, the owner's link

    // The first worker's own slice holds things as well.
    wasm_slice_begin(0);
    wasm_grace_put(&g, 10);
    assert(!wasm_grace_take(&g));
    wasm_slice_end(0);
    assert(wasm_grace_take(&g) == 10);
    // HELPER and LATER ran slices and run none any more, as workers that were stopped: nothing waits
    // for them.
    wasm_grace_put(&g, 10);
    assert(wasm_grace_take(&g) == 10);

    // A native wasm guest's call holds what may be in its hands (`loose`), until none is seen to run.
    WasmGrace loose = {.loose = 1};
    wasm_loose_call_begin();
    wasm_grace_put(&g, 10);
    assert(wasm_grace_take(&g) == 10); // an owner that does not ask for it
    wasm_grace_put(&loose, 10);
    assert(!wasm_grace_take(&loose));
    wasm_loose_call_begin();
    wasm_loose_call_end();
    assert(!wasm_grace_take(&loose));
    wasm_loose_call_end();
    assert(wasm_grace_take(&loose) == 10);
    wasm_grace_put(&loose, 10); // one that begins after does not
    wasm_loose_call_begin();
    assert(wasm_grace_take(&loose) == 10);
    wasm_loose_call_end();
}

// A window on the pool, whose question for an equal chunk (dedup_ro) notes the generation that another
// thread would read right then, while the window names the chunk still.
enum { MANY = 64, FIRST = 1, TWIN = 2, LAZY = 3, FORKED = 4, REST = 5, WINDOW = REST + MANY };
static GuestPaged window;
static GuestPagedHost host;
static uint64_t read_between;

static uintptr_t noted_dedup(void *context, uintptr_t chunk) {
    uintptr_t peer = chunks.dedup_ro(context, chunk);
    read_between = wasm_memory_dedup_gen();
    return peer;
}

static uint64_t at(unsigned chunk) { return (uint64_t)chunk << WASM_CHUNK_SHIFT; }
static uint64_t word(size_t i) { return (i + 1) * UINT64_C(0x9e3779b97f4a7c15); }
static void fill(uintptr_t chunk, size_t from, size_t to) {
    for (size_t i = from / 8; i < to / 8; ++i) ((uint64_t *)chunk)[i] = word(i);
}
static int filled(uintptr_t chunk) {
    for (size_t i = 0; i < WASM_CHUNK_BYTES / 8; ++i)
        if (((const uint64_t *)chunk)[i] != word(i)) return 0;
    return 1;
}

static uint64_t stats(unsigned which) { // vmia_memory_stats': 0 all, 2 free, 6 waiting; the last, 7, untaken pages
    uint64_t out[8];
    vmia_memory_stats(out);
    return out[which];
}

// `chunk` was replaced just now, while HELPER's slice, which has its address, runs.
static void check_waits_for_helper(uintptr_t chunk) {
    enum { TAKEN = 40 }; // more than the pool grows by at once
    uintptr_t taken[TAKEN];
    assert(wasm_memory_dedup_gen() != read_between);
    wasm_memory_take_back();
    assert(stats(6) == 1);
    for (int i = 0; i < TAKEN; ++i) {
        taken[i] = fresh_chunk();
        assert(taken[i] && taken[i] != chunk);
        memset((void *)taken[i], 0xee, WASM_CHUNK_BYTES);
        dirty[number(taken[i])] = (uint16_t)((1u << PAGES) - 1);
    }
    assert(filled(chunk));
    for (int i = 0; i < TAKEN; ++i) pool_chunk(taken[i]);
    wasm_slice_begin(LATER);
    wasm_slice_end(HELPER);
    wasm_memory_take_back();
    assert(stats(6) == 0);
    uintptr_t again = fresh_chunk();
    assert(again == chunk); // the last to come is the first to go
    pool_chunk(again);
    wasm_slice_end(LATER);
}

static void check_replaced(void) {
    assert(!zero_chunk());
    host = chunks;
    host.dedup_ro = noted_dedup;
    void *tables = calloc(1, guest_paged_table_bytes(WASM_CHUNK_SHIFT, at(WINDOW)));
    assert(tables);
    guest_paged_init(&window, &host, WASM_CHUNK_SHIFT, at(WINDOW), tables);

    // mprotect.
    assert(!guest_paged_map(&window, at(FIRST), 2 * WASM_CHUNK_BYTES, RW));
    assert(guest_paged_own(&window, at(FIRST), 2 * WASM_CHUNK_BYTES) == 2 * WASM_CHUNK_BYTES);
    fill(window.slot[FIRST], 0, WASM_CHUNK_BYTES);
    fill(window.slot[TWIN], 0, WASM_CHUNK_BYTES);
    guest_paged_protect(&window, at(FIRST), WASM_CHUNK_BYTES, READ);
    uintptr_t kept = window.slot[TWIN];
    wasm_slice_begin(HELPER);
    guest_paged_protect(&window, at(TWIN), WASM_CHUNK_BYTES, READ);
    assert(window.slot[TWIN] == window.slot[FIRST] && window.slot[TWIN] != kept);
    check_waits_for_helper(kept);

    // A lazy restore (host/nommu/snapshot_lazy.c): the pages that came can be read, and are, while the
    // others come; the last one makes the chunk an equal one.
    enum { HALF = WASM_CHUNK_BYTES / 2 };
    assert(!guest_paged_map(&window, at(LAZY), WASM_CHUNK_BYTES, READ));
    guest_paged_set_lazy(&window, at(LAZY), WASM_CHUNK_BYTES, 1);
    for (unsigned half = 0; half < 2; ++half) {
        uint64_t from = at(LAZY) + half * HALF;
        assert(guest_paged_own(&window, from, HALF) == HALF);
        if (half) {
            assert(window.slot[LAZY] == kept);
            wasm_slice_begin(HELPER);
        }
        kept = window.slot[LAZY];
        fill(kept, half * HALF, (half + 1) * HALF);
        host.dirty(host.context, kept + half * HALF, HALF);
        guest_paged_set_lazy(&window, from, HALF, 0);
    }
    assert(window.slot[LAZY] == window.slot[FIRST] && window.slot[LAZY] != kept);
    check_waits_for_helper(kept);
}

static void check_forked(void) {
    static GuestPaged child;
    void *tables = calloc(1, guest_paged_table_bytes(WASM_CHUNK_SHIFT, at(WINDOW)));
    assert(tables);
    guest_paged_init(&child, &host, WASM_CHUNK_SHIFT, at(WINDOW), tables);
    assert(!guest_paged_map(&window, at(FORKED), WASM_CHUNK_BYTES, RW));
    assert(guest_paged_own(&window, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES);
    uintptr_t kept = window.slot[FORKED];
    fill(kept, 0, WASM_CHUNK_BYTES);
    assert(!guest_paged_map(&child, at(FORKED), WASM_CHUNK_BYTES, RW));
    assert(!guest_paged_fork(&child, &window, at(FORKED), WASM_CHUNK_BYTES) && child.slot[FORKED] == kept);

    wasm_slice_begin(HELPER); // has `kept` from `window`
    guest_paged_protect(&window, at(FORKED), WASM_CHUNK_BYTES, READ);
    assert(guest_paged_own(&child, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES);
    memset((void *)child.slot[FORKED], 0xee, WASM_CHUNK_BYTES);
    assert(filled(kept));
    assert(window.slot[FORKED] == kept && stats(6) == 0);
    guest_paged_clear(&child);
    guest_paged_destroy(&child);

    // `window` holds it alone once the child's hold is over with the slice: replaced as any other.
    wasm_slice_end(HELPER);
    wasm_memory_take_back();
    wasm_slice_begin(HELPER);
    guest_paged_protect(&window, at(FORKED), WASM_CHUNK_BYTES, READ);
    assert(window.slot[FORKED] == window.slot[FIRST]);
    check_waits_for_helper(kept);
}

// A first write moves a chunk that a fork shares, beside a slice that reads it for the same window: the
// other window does not have it alone before that slice is over, and so never writes it in place.
static void check_left(void) {
    static GuestPaged child;
    void *tables = calloc(1, guest_paged_table_bytes(WASM_CHUNK_SHIFT, at(WINDOW)));
    assert(tables);
    for (int early = 0; early < 2; ++early) { // whether the child writes while the slice runs
        guest_paged_init(&child, &host, WASM_CHUNK_SHIFT, at(WINDOW), tables);
        guest_paged_unmap(&window, at(FORKED), WASM_CHUNK_BYTES);
        assert(!guest_paged_map(&window, at(FORKED), WASM_CHUNK_BYTES, RW));
        assert(guest_paged_own(&window, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES);
        uintptr_t kept = window.slot[FORKED];
        fill(kept, 0, WASM_CHUNK_BYTES);
        assert(!guest_paged_map(&child, at(FORKED), WASM_CHUNK_BYTES, RW));
        assert(!guest_paged_fork(&child, &window, at(FORKED), WASM_CHUNK_BYTES) && child.slot[FORKED] == kept);
        wasm_slice_begin(HELPER); // has `kept` from `window`
        assert(guest_paged_own(&window, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES && window.slot[FORKED] != kept);
        wasm_memory_take_back();
        assert(host.shared(host.context, kept));
        if (early) {
            assert(guest_paged_own(&child, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES && child.slot[FORKED] != kept);
            memset((void *)child.slot[FORKED], 0xee, WASM_CHUNK_BYTES);
            wasm_memory_take_back();
            assert(filled(kept) && holders[number(kept)] == 2); // the two windows that left it
        }
        wasm_slice_end(HELPER);
        wasm_memory_take_back(); // the child's hold came after the window's: it may take a round more
        wasm_memory_take_back();
        assert(holders[number(kept)] == !early && !left_count);
        if (!early) assert(guest_paged_own(&child, at(FORKED), WASM_CHUNK_BYTES) == WASM_CHUNK_BYTES && child.slot[FORKED] == kept);
        guest_paged_clear(&child);
        guest_paged_destroy(&child);
    }
    free(tables);
}

// MANY chunks replaced in each round, beside a slice that is over by the next.
static void check_many(void) {
    const uint64_t size = (uint64_t)MANY * WASM_CHUNK_BYTES;
    assert(!guest_paged_map(&window, at(REST), size, RW));
    assert(guest_paged_own(&window, at(REST), size) == size);
    for (unsigned i = REST; i < WINDOW; ++i) fill(window.slot[i], 0, WASM_CHUNK_BYTES);
    uint64_t total = 0;
    for (int round = 0; round < 8; ++round) {
        int before = wanted;
        wasm_slice_begin(HELPER);
        guest_paged_protect(&window, at(REST), size, READ);
        for (unsigned i = REST; i < WINDOW; ++i) assert(window.slot[i] == window.slot[FIRST]);
        assert(stats(6) == MANY && wanted == before + 1);
        wasm_memory_take_back();
        assert(stats(6) == MANY);
        wasm_slice_end(HELPER);
        wasm_memory_take_back();
        assert(stats(6) == 0);
        if (!round) total = stats(0);
        guest_paged_protect(&window, at(REST), size, RW);
        assert(guest_paged_own(&window, at(REST), size) == size);
        assert(stats(0) == total);
    }
    guest_paged_clear(&window);
    wasm_memory_take_back(); // what the first writes left
    wasm_memory_take_back();
    assert(!left_count);
    assert(stats(0) == stats(2) + 1); // the chunk of zeroes is the pool's own
    guest_paged_destroy(&window);
}

int main(void) {
    check_grace();
    check_replaced();
    check_forked();
    check_left();
    check_many();
    puts("chunk_pool: ok");
    return 0;
}
