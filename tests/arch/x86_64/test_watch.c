// The write watches both shadow engines share (engine/shadow/watch.h), against a host and an engine
// that only record what they are asked: which pages are read-only, what is written through the
// second view, which code is dropped. Checked: a replayed write leaves its page read-only and drops
// only the code of the bytes it wrote; a burst of writes takes the release and holds it; a
// translation from the page ends a burst; refused and cross-page stores take the release; a write
// to a released page is retried, and to a page whose mapping changed is the guest's; with an
// architecture whose guests name the code they change, a page is trusted once its writes have been
// named SHADOW_WATCH_TRUST times, then audited, and distrusted for good when its code changed
// without a word; shared code is dropped by object, and only where a view of it was written.

#include "engine/shadow/watch.h"
#include "check.h"

#include <string.h>

enum { PAGE = 4096, PAGES = 64, BASE = 0x100000 };

static unsigned char memory_bytes[PAGES * PAGE];
static int read_only[PAGES];
static int64_t clock_ns;
static int verified, verify_result, drops, write_fails;
static uint64_t dropped_start[64], dropped_size[64];

static int fake_protect(void *engine, uint64_t address, size_t size, int writable, int shared) {
    (void)engine, (void)shared;
    for (uint64_t a = address; a < address + size; a += PAGE) read_only[(a - BASE) / PAGE] = !writable;
    return 0;
}

static int fake_write_through(void *engine, uint64_t address, const void *bytes, size_t size) {
    (void)engine;
    if (write_fails) return -1;
    memcpy(memory_bytes + (address - BASE), bytes, size);
    return 0;
}

static void fake_drop(void *engine, uint64_t start, uint64_t size) {
    (void)engine;
    if (drops < 64) {
        dropped_start[drops] = start;
        dropped_size[drops] = size;
    }
    ++drops;
}

static int fake_verify(void *engine, uint64_t start, uint64_t size) {
    (void)engine, (void)start, (void)size;
    ++verified;
    return verify_result;
}

static int64_t fake_now(void) { return clock_ns; }

static ShadowWatchOps ops = {
    .protect = fake_protect, .write_through = fake_write_through, .drop_code = fake_drop, .now_ns = fake_now,
};

static GuestRegion regions[8];
static GuestMemory memory = {.regions = regions};
static ShadowWatch watch;

static void start(int with_verify) {
    memset(read_only, 0, sizeof(read_only));
    memset(memory_bytes, 0, sizeof(memory_bytes));
    drops = verified = verify_result = write_fails = 0;
    clock_ns = 1000000000;
    ops.verify = with_verify ? fake_verify : NULL;
    shadow_watch_reset(&watch);
    shadow_watch_init(&watch, &ops, NULL, &memory, PAGE);
}

static ArchStore store_at(uint64_t address, uint32_t size, unsigned char value) {
    ArchStore store = {.address = address, .size = size, .length = 3, .writeback = -1};
    memset(store.bytes, value, size);
    return store;
}

static void replay(void) {
    start(0);
    uint64_t page = BASE + 3 * PAGE;
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    CHECK(read_only[3]);
    CHECK_EQ(shadow_watch_arm(&watch, page), 0);
    ArchStore store = store_at(page + 100, 8, 0x5a);
    CHECK_EQ(shadow_watch_fault(&watch, page + 100, &store), SHADOW_WATCH_REPLAYED);
    CHECK(read_only[3]);
    CHECK_EQ(memory_bytes[3 * PAGE + 100], 0x5a);
    CHECK_EQ(memory_bytes[3 * PAGE + 107], 0x5a);
    CHECK_EQ(memory_bytes[3 * PAGE + 108], 0);
    CHECK_EQ(drops, 1);
    CHECK_EQ(dropped_start[0], page + 100);
    CHECK_EQ(dropped_size[0], 8);
    CHECK_EQ(watch.stats.replays, 1);
    // A store the decoder refused, one across two pages, and one the view cannot write: released.
    CHECK_EQ(shadow_watch_fault(&watch, page + 8, NULL), SHADOW_WATCH_RETRY);
    CHECK(!read_only[3]);
    CHECK_EQ(dropped_start[1], page);
    CHECK_EQ(dropped_size[1], PAGE);
    // Released: a write that faulted before is retried.
    CHECK_EQ(shadow_watch_fault(&watch, page + 8, &store), SHADOW_WATCH_RETRY);
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    ArchStore across = store_at(page + PAGE - 4, 8, 1);
    CHECK_EQ(shadow_watch_fault(&watch, page + PAGE - 4, &across), SHADOW_WATCH_RETRY);
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    write_fails = 1;
    CHECK_EQ(shadow_watch_fault(&watch, page + 100, &store), SHADOW_WATCH_RETRY);
    CHECK_EQ(watch.stats.releases, 3);
    // Not a watched page, and a page whose mapping changed: the guest's fault.
    CHECK_EQ(shadow_watch_fault(&watch, BASE + 9 * PAGE, &store), SHADOW_WATCH_GUEST);
    shadow_watch_changed(&watch, page, PAGE, 1);
    CHECK_EQ(shadow_watch_fault(&watch, page + 100, &store), SHADOW_WATCH_GUEST);
    // A release of a page never watched still makes a write that faulted on it a retry.
    CHECK_EQ(shadow_watch_release(&watch, BASE + 5 * PAGE), 0);
    CHECK_EQ(shadow_watch_fault(&watch, BASE + 5 * PAGE, &store), SHADOW_WATCH_RETRY);
}

static void bursts(void) {
    start(0);
    uint64_t page = BASE;
    shadow_watch_arm(&watch, page);
    // A patch before each run: never a burst.
    for (int i = 0; i < 4 * SHADOW_WATCH_BURST; ++i) {
        ArchStore store = store_at(page + 16 * (unsigned)i, 4, (unsigned char)i);
        clock_ns += 1000;
        CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
        shadow_watch_arm(&watch, page);
    }
    // Writes far apart in time: never a burst either.
    for (int i = 0; i < 4 * SHADOW_WATCH_BURST; ++i) {
        ArchStore store = store_at(page + 8, 4, 1);
        clock_ns += 2 * SHADOW_WATCH_BURST_GAP_NS;
        CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
    }
    CHECK_EQ(watch.stats.bursts, 0);
    clock_ns += 2 * SHADOW_WATCH_BURST_GAP_NS;
    // A run of writes: SHADOW_WATCH_BURST replays, then the release.
    for (int i = 0; i < SHADOW_WATCH_BURST; ++i) {
        ArchStore store = store_at(page + 8 * (unsigned)i, 8, 2);
        clock_ns += 100;
        CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
    }
    ArchStore store = store_at(page + 512, 8, 3);
    clock_ns += 100;
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_RETRY);
    CHECK_EQ(watch.stats.bursts, 1);
    CHECK(!read_only[0]);
    // Held: watched again, the next write takes the release at once.
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    clock_ns += SHADOW_WATCH_HOLD_NS / 2;
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_RETRY);
    // After the hold, replays again.
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    clock_ns += SHADOW_WATCH_HOLD_NS;
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
    // Without the second view, every write is released.
    ops.write_through = NULL;
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_RETRY);
    ops.write_through = fake_write_through;
}

static int dropped(uint64_t start, uint64_t size) {
    for (int i = 0; i < drops && i < 64; ++i)
        if (dropped_start[i] == start && dropped_size[i] == size) return 1;
    return 0;
}

// Writes four bytes at `address` of a watched page, replayed.
static void patch(uint64_t address) {
    ArchStore store = store_at(address, 4, 9);
    clock_ns += 1000 * 1000;
    CHECK_EQ(shadow_watch_fault(&watch, address, &store), SHADOW_WATCH_REPLAYED);
}

static void trust(void) {
    start(1);
    // Writes never named: never trusted (their lines stay pending).
    uint64_t silent = BASE;
    shadow_watch_arm(&watch, silent);
    for (int i = 0; i < 2 * SHADOW_WATCH_TRUST; ++i) {
        patch(silent + 64 * (unsigned)i);
        shadow_watch_arm(&watch, silent);
    }
    shadow_watch_synced(&watch, silent + 4000, 64);
    CHECK_EQ(shadow_watch_page_state(&watch, silent), 1);
    // Each write named before its code runs: trusted the SHADOW_WATCH_TRUST-th time.
    uint64_t page = BASE + 2 * PAGE;
    shadow_watch_arm(&watch, page);
    for (int i = 0; i < SHADOW_WATCH_TRUST; ++i) {
        CHECK_EQ(shadow_watch_page_state(&watch, page), 1);
        patch(page + 128 * (unsigned)i + 8);
        drops = 0;
        shadow_watch_synced(&watch, page + 128 * (unsigned)i, 64);
        CHECK(dropped(page + 128 * (unsigned)i, 64));
        CHECK_EQ(shadow_watch_arm(&watch, page), 0);
    }
    CHECK_EQ(shadow_watch_page_state(&watch, page), 3);
    CHECK(!read_only[2]);
    CHECK_EQ(watch.stats.trusts, 1);
    CHECK_EQ(watch.stats.syncs, 1 + SHADOW_WATCH_TRUST);
    // Trusted: watched without protection; a write that faulted before is retried.
    CHECK_EQ(shadow_watch_arm(&watch, page), 0);
    CHECK(!read_only[2]);
    ArchStore late = store_at(page + 8, 4, 1);
    CHECK_EQ(shadow_watch_fault(&watch, page + 8, &late), SHADOW_WATCH_RETRY);
    // Named code goes; the rest is checked at most every SHADOW_WATCH_AUDIT_NS.
    drops = 0;
    shadow_watch_synced(&watch, page + 1024, 128);
    CHECK(dropped(page + 1024, 128));
    CHECK_EQ(verified, 0);
    clock_ns += SHADOW_WATCH_AUDIT_NS;
    shadow_watch_synced(&watch, page + 1024, 128);
    CHECK_EQ(verified, 1);
    CHECK_EQ(shadow_watch_page_state(&watch, page), 3);
    // Code changed without a word: the trust ends, the page's code goes, and it is watched again.
    clock_ns += SHADOW_WATCH_AUDIT_NS;
    verify_result = 1;
    drops = 0;
    shadow_watch_synced(&watch, page + 1024, 128);
    CHECK_EQ(watch.stats.distrusts, 1);
    CHECK(dropped(page, PAGE));
    CHECK_EQ(shadow_watch_page_state(&watch, page), 2);
    CHECK_EQ(shadow_watch_arm(&watch, page), 1);
    CHECK(read_only[2]);
    // Never trusted again while its record lives.
    for (int i = 0; i < 2 * SHADOW_WATCH_TRUST; ++i) {
        patch(page + 64 * (unsigned)i);
        shadow_watch_synced(&watch, page + 64 * (unsigned)i, 64);
    }
    CHECK_EQ(shadow_watch_page_state(&watch, page), 1);
    CHECK_EQ(watch.stats.trusts, 1);
    // Two writes, named one at a time: one more confirmation, once both are.
    uint64_t pair = BASE + 4 * PAGE;
    shadow_watch_arm(&watch, pair);
    for (int i = 0; i < SHADOW_WATCH_TRUST - 1; ++i) {
        patch(pair + 64);
        patch(pair + 512);
        shadow_watch_synced(&watch, pair + 64, 64);
        CHECK_EQ(shadow_watch_page_state(&watch, pair), 1);
        shadow_watch_synced(&watch, pair + 512, 64);
    }
    CHECK_EQ(shadow_watch_page_state(&watch, pair), 1);
    patch(pair + 64);
    patch(pair + 512);
    shadow_watch_synced(&watch, pair, 1024); // one range over both: the last confirmation
    CHECK_EQ(shadow_watch_page_state(&watch, pair), 3);
    // A host write scope drops a trusted page's code too; a change of memory ends the trust.
    drops = 0;
    shadow_watch_host_enter(&watch);
    CHECK(dropped(pair, PAGE));
    shadow_watch_host_leave(&watch);
    shadow_watch_changed(&watch, pair, PAGE, 1);
    CHECK_EQ(shadow_watch_page_state(&watch, pair), 0);
    // Without verify (an architecture whose guests do not say), synced does nothing.
    start(0);
    shadow_watch_arm(&watch, page);
    patch(page);
    drops = 0;
    shadow_watch_synced(&watch, page, 64);
    CHECK_EQ(drops, 0);
    CHECK_EQ(watch.stats.syncs, 0);
}

static void shared(void) {
    // Object 1 at 2 pages: executable at BASE, writable at BASE + 8 pages (the views swapped by an
    // offset of one page); object 2: executable at BASE + 16, writable at BASE + 24.
    regions[0] = (GuestRegion){.start = {BASE}, .size = 2 * PAGE, .permissions = GUEST_READ | GUEST_EXEC | GUEST_SHARED, .object = {1, 1}};
    regions[1] = (GuestRegion){.start = {BASE + 8 * PAGE}, .size = 2 * PAGE, .permissions = GUEST_READ | GUEST_WRITE | GUEST_SHARED, .object = {1, 1}, .offset = PAGE};
    regions[2] = (GuestRegion){.start = {BASE + 16 * PAGE}, .size = PAGE, .permissions = GUEST_READ | GUEST_EXEC | GUEST_SHARED, .object = {2, 1}};
    regions[3] = (GuestRegion){.start = {BASE + 24 * PAGE}, .size = PAGE, .permissions = GUEST_READ | GUEST_WRITE | GUEST_SHARED, .object = {2, 1}};
    regions[4] = (GuestRegion){.start = {BASE + 32 * PAGE}, .size = PAGE, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    memory.region_count = 5;
    start(0);
    // Code of object 1's page 1 (BASE + PAGE): its view is BASE + 8 pages.
    CHECK_EQ(shadow_watch_arm_shared(&watch, BASE + PAGE + 64), 0);
    CHECK(read_only[8]);
    CHECK(!read_only[9]);
    CHECK_EQ(shadow_watch_arm_shared(&watch, BASE + 16 * PAGE), 0);
    CHECK(read_only[24]);
    // A write through the view: replayed, only those bytes of object 1's code go.
    ArchStore store = store_at(BASE + 8 * PAGE + 40, 4, 7);
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
    CHECK(dropped(BASE + PAGE + 40, 4));
    CHECK(read_only[8]);
    CHECK_EQ(watch.stats.alias_faults, 1);
    // Released: all of the object page's code goes, and nothing of object 2.
    drops = 0;
    CHECK_EQ(shadow_watch_fault(&watch, store.address, NULL), SHADOW_WATCH_RETRY);
    CHECK(dropped(BASE + PAGE, PAGE));
    for (int i = 0; i < drops; ++i) CHECK(dropped_start[i] < BASE + 16 * PAGE || dropped_start[i] >= BASE + 17 * PAGE);
    CHECK(read_only[24]);
    // A change of private memory leaves shared code alone; of object 2's view, drops object 2's.
    drops = 0;
    shadow_watch_changed(&watch, BASE + 32 * PAGE, PAGE, 1);
    CHECK_EQ(drops, 0);
    CHECK_EQ(watch.stats.object_drops, 0);
    shadow_watch_changed(&watch, BASE + 24 * PAGE, PAGE, 1);
    CHECK(dropped(BASE + 16 * PAGE, PAGE));
    CHECK_EQ(watch.stats.object_drops, 1);
    CHECK(!read_only[24]);
    // Something new mapped (a hole): all shared code goes.
    CHECK_EQ(shadow_watch_arm_shared(&watch, BASE + 16 * PAGE), 0);
    CHECK_EQ(shadow_watch_arm_shared(&watch, BASE), 0);
    drops = 0;
    shadow_watch_changed(&watch, BASE + 40 * PAGE, PAGE, 1);
    CHECK(dropped(BASE + 16 * PAGE, PAGE));
    CHECK(dropped(BASE, PAGE));
    CHECK_EQ(watch.shared_count, 0);

    // Memory without objects: every writable shared mapping, and a write to any drops all.
    for (int i = 0; i < 4; ++i) regions[i].object = (KernelObjectId){0, 0};
    start(0);
    CHECK_EQ(shadow_watch_arm_shared(&watch, BASE), 0);
    CHECK(read_only[8] && read_only[9] && read_only[24]);
    drops = 0;
    CHECK_EQ(shadow_watch_fault(&watch, BASE + 24 * PAGE + 4, &store), SHADOW_WATCH_RETRY);
    CHECK(!read_only[8] && !read_only[24]);
    CHECK(dropped(BASE, 2 * PAGE));
    CHECK(dropped(BASE + 16 * PAGE, PAGE));
    CHECK_EQ(watch.stats.shared_drops, 1);
    // A write that faulted at the same time is retried.
    CHECK_EQ(shadow_watch_fault(&watch, BASE + 9 * PAGE, &store), SHADOW_WATCH_RETRY);
    memory.region_count = 0;
}

// A host page of four guest pages, one of which the guest cannot write: a write there is the
// guest's fault, both ways, and a store into it from the next guest page too.
static void large_pages(void) {
    regions[0] = (GuestRegion){.start = {BASE}, .size = 3 * PAGE, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    regions[1] = (GuestRegion){.start = {BASE + 3 * PAGE}, .size = PAGE, .permissions = GUEST_READ | GUEST_EXEC};
    memory.region_count = 2;
    memory.page_size = PAGE;
    start(0);
    shadow_watch_init(&watch, &ops, NULL, &memory, 4 * PAGE);
    CHECK_EQ(shadow_watch_arm(&watch, BASE), 1);
    ArchStore store = store_at(BASE + 100, 4, 1);
    CHECK_EQ(shadow_watch_fault(&watch, store.address, &store), SHADOW_WATCH_REPLAYED);
    ArchStore denied = store_at(BASE + 3 * PAGE + 8, 4, 1);
    CHECK_EQ(shadow_watch_fault(&watch, denied.address, &denied), SHADOW_WATCH_GUEST);
    CHECK_EQ(shadow_watch_fault(&watch, denied.address, NULL), SHADOW_WATCH_GUEST);
    ArchStore across = store_at(BASE + 3 * PAGE - 4, 8, 1);
    CHECK_EQ(shadow_watch_fault(&watch, across.address, &across), SHADOW_WATCH_GUEST);
    CHECK(read_only[0]);
    shadow_watch_reset(&watch);
    memory.region_count = 0;
    memory.page_size = 0;
}

static void host_scopes(void) {
    start(0);
    shadow_watch_arm(&watch, BASE);
    shadow_watch_arm(&watch, BASE + PAGE);
    shadow_watch_host_enter(&watch);
    CHECK(!read_only[0] && !read_only[1]);
    // Nothing is protected while a scope is open.
    CHECK_EQ(shadow_watch_arm(&watch, BASE + 2 * PAGE), 1);
    CHECK(!read_only[2]);
    shadow_watch_host_leave(&watch);
    CHECK_EQ(shadow_watch_arm(&watch, BASE + 2 * PAGE), 1);
    CHECK(read_only[2]);
    shadow_watch_reset(&watch);
    CHECK_EQ(watch.page_count, 0);
}

int main(void) {
    replay();
    bursts();
    trust();
    shared();
    large_pages();
    host_scopes();
    shadow_watch_reset(&watch);
    return check_result();
}
