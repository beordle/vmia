// A paged guest window (arch/window.h; core/mm/guest_paged.h): the tables as mappings come and go
// (memory never written is the chunk of zeroes, a chunk of its own once written, the translated
// code's entries from each chunk's pages, zero again once everything is unmapped), copy on write
// across a fork, shared memory, mremap's moves, a file's bytes borrowed in place, the pieces of guest memory that lie on the host in one piece, and core's copies
// across chunks that do not (core/guest.h, guest_memory_read and the rest).

#include "check.h"
#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"

#include <stdlib.h>
#include <string.h>

enum { SHIFT = 16, CHUNK = 1 << SHIFT, PAGE = 4096, SPACE = 64 * CHUNK, POOL = 8 };

// The host: POOL chunks, handed out from the last down, so that guest chunks next to each other are
// not next to each other on the host (and the other way round: chunk 1 lies right below chunk 0);
// and a chunk of zeroes apart.
static unsigned char *pool, *zero;
static int holders[POOL], takes, gives, limit = POOL;

static int number(uintptr_t chunk) { return (int)((chunk - (uintptr_t)pool) / CHUNK); }
// Bytes lent (guest_paged_borrow) are no chunk of the pool's.
static int lent(uintptr_t chunk) { return chunk < (uintptr_t)pool || chunk >= (uintptr_t)pool + (size_t)POOL * CHUNK; }

static uintptr_t copy(void *context, uintptr_t from) {
    (void)context;
    int used = 0;
    for (int i = 0; i < POOL; ++i) used += holders[i] != 0;
    for (int i = POOL - 1; i >= 0 && used < limit; --i)
        if (!holders[i]) {
            holders[i] = 1;
            ++takes;
            memcpy(pool + (size_t)i * CHUNK, (const void *)from, CHUNK);
            return (uintptr_t)(pool + (size_t)i * CHUNK);
        }
    return 0;
}

static void hold(void *context, uintptr_t chunk) {
    (void)context;
    if (!lent(chunk)) ++holders[number(chunk)];
}

static uintptr_t ro_indexed[POOL];

static void ro_evict(uintptr_t chunk) {
    if (lent(chunk)) return;
    int n = number(chunk);
    for (int i = 0; i < POOL; ++i)
        if (ro_indexed[i] == (uintptr_t)(pool + (size_t)n * CHUNK)) ro_indexed[i] = 0;
}

static uintptr_t mock_dedup_ro(void *context, uintptr_t chunk) {
    (void)context;
    if (lent(chunk)) return 0;
    for (int i = 0; i < POOL; ++i) {
        uintptr_t peer = ro_indexed[i];
        if (peer && peer != chunk && holders[number(peer)] > 0 &&
            memcmp((const void *)peer, (const void *)chunk, CHUNK) == 0) {
            ++holders[number(peer)];
            return peer;
        }
    }
    for (int i = 0; i < POOL; ++i) {
        if (!ro_indexed[i] || ro_indexed[i] == chunk) {
            ro_indexed[i] = chunk;
            break;
        }
    }
    return 0;
}

static void give(void *context, uintptr_t chunk) {
    (void)context;
    if (!lent(chunk) && !--holders[number(chunk)]) {
        ro_evict(chunk);
        ++gives;
    }
}

static int shared(void *context, uintptr_t chunk) {
    (void)context;
    return lent(chunk) || holders[number(chunk)] > 1;
}

static void clear(void *context, uintptr_t at, size_t size) {
    (void)context;
    ro_evict(at & ~(uintptr_t)(CHUNK - 1));
    memset((void *)at, 0, size);
}

static uintptr_t held_before_dirty; // a chunk another window comes to hold just before the host hears of a write

static void dirty(void *context, uintptr_t at, size_t size) {
    (void)size;
    uintptr_t chunk = at & ~(uintptr_t)(CHUNK - 1);
    if (chunk == held_before_dirty) hold(context, chunk), held_before_dirty = 0;
    ro_evict(chunk);
}

static GuestPagedHost host = {0, copy, hold, give, shared, clear, dirty, NULL, NULL, NULL};

static int all_zero(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i]) return 0;
    return 1;
}

typedef struct {
    GuestPaged paged;
    GuestRegion region;
    GuestMemory memory;
    unsigned char *tables;
} Space;

// A window whose memory has one region, [start, start + size), readable and writable.
static void space_init(Space *space, uint64_t start, uint64_t size) {
    size_t bytes = guest_paged_table_bytes(SHIFT, SPACE);
    space->tables = aligned_alloc(8, bytes);
    memset(space->tables, 0, bytes);
    guest_paged_init(&space->paged, &host, SHIFT, SPACE, space->tables);
    space->region = (GuestRegion){.start = {start}, .size = size, .permissions = GUEST_READ | GUEST_WRITE};
    space->memory = (GuestMemory){.regions = &space->region, .region_count = 1, .page_size = PAGE,
                                  .window = &space->paged.view, .paged = &space->paged};
}

static int copy_bits(const GuestPaged *paged, uint64_t chunk) {
    return (paged->pages[chunk * (CHUNK / PAGE)] & GUEST_WINDOW_PAGE_COPY) != 0;
}

// An extent (guest_window_paged_extent) of each page of the window, asked for each kind of access: all of it
// may be accessed so at the host address it says, and the page beyond each end that is within reach
// may not, or is somewhere else.
static void check_extents(const GuestWindow *w, uint32_t reach) {
    unsigned kinds[] = {GUEST_WINDOW_PAGE_READ, GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE};
    for (uint64_t at = 100; at < SPACE; at += PAGE)
        for (int k = 0; k < 2; ++k) {
            GuestWindowExtent e = {0};
            uint64_t page = at & ~(uint64_t)(PAGE - 1);
            uintptr_t host = guest_window_paged_page(w, page >> GUEST_WINDOW_PAGE_SHIFT, kinds[k]);
            int apart = w->pages[page >> GUEST_WINDOW_PAGE_SHIFT] & GUEST_WINDOW_PAGE_APART;
            CHECK_EQ(host, apart ? 0 : guest_window_paged_access(w, page, PAGE, kinds[k]));
            CHECK_EQ(guest_window_paged_extent(w, at, 8, kinds[k], reach, &e), host != 0);
            if (!host) continue;
            CHECK(e.low <= page && e.low + e.bytes >= page + PAGE && e.low + e.bytes <= SPACE);
            for (uint64_t p = e.low; p < e.low + e.bytes; p += PAGE)
                CHECK_EQ(guest_window_paged_access(w, p, PAGE, kinds[k]), e.host + (uintptr_t)(p - e.low));
            uint64_t end = e.low + e.bytes;
            if (end < SPACE && end - at < reach)
                CHECK(guest_window_paged_page(w, end >> GUEST_WINDOW_PAGE_SHIFT, kinds[k]) != e.host + (uintptr_t)e.bytes);
            if (e.low && at - e.low < reach)
                CHECK(guest_window_paged_page(w, (e.low >> GUEST_WINDOW_PAGE_SHIFT) - 1, kinds[k]) != e.host - PAGE);
            // As much as is asked for has to be in it.
            if (end - at < 1u << 20) CHECK_EQ(guest_window_paged_extent(w, at, (uint32_t)(end - at) + (end - at >= reach ? PAGE * 64 : 1), kinds[k], reach, &e), 0);
        }
}

// guest_paged_loaded: pages marked lazy, and pages not mapped, are not; one that allows nothing is.
static void check_loaded(void) {
    const unsigned RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
    enum { PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT };
    Space s;
    space_init(&s, CHUNK, 2 * CHUNK);
    GuestPaged *paged = &s.paged;
    CHECK_EQ(guest_paged_loaded(paged, CHUNK, 1), 0);
    CHECK_EQ(guest_paged_map(paged, CHUNK, 2 * CHUNK, RW), 0);
    CHECK_EQ(guest_paged_loaded(paged, CHUNK, 2 * CHUNK), 1);
    CHECK_EQ(guest_paged_loaded(paged, CHUNK, 2 * CHUNK + 1), 0);
    guest_paged_set_lazy(paged, 2 * CHUNK, PAGE, 1);
    CHECK_EQ(guest_paged_loaded(paged, CHUNK, CHUNK), 1);
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK - 4, 4), 1);
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK - 4, 5), 0);
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK + PAGE - 1, 1), 0);
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK + PAGE, CHUNK - PAGE), 1);
    guest_paged_protect(paged, 2 * CHUNK, 2 * PAGE, 0); // keeps the mark, and is itself no mark
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK, 1), 0);
    CHECK_EQ(guest_paged_loaded(paged, 2 * CHUNK + PAGE, PAGE), 1);
    guest_paged_set_lazy(paged, 2 * CHUNK, PAGE, 0);
    CHECK_EQ(guest_paged_loaded(paged, CHUNK, 2 * CHUNK), 1);
    CHECK_EQ(guest_paged_loaded(paged, SPACE - 1, 2), 0); // beyond the window
    guest_paged_unmap(paged, CHUNK, 2 * CHUNK);
    guest_paged_destroy(paged);
    free(s.tables);
}

int main(void) {
    pool = aligned_alloc(CHUNK, (size_t)POOL * CHUNK);
    zero = aligned_alloc(CHUNK, CHUNK);
    memset(zero, 0, CHUNK);
    host.zero = (uintptr_t)zero;
    check_loaded();
    const unsigned RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
    Space a;
    space_init(&a, 2 * CHUNK, 3 * CHUNK);
    GuestPaged *paged = &a.paged;
    const GuestWindow *w = &paged->view;

    // Two chunks mapped: the chunk of zeroes for both, read through, no store entry, no memory taken.
    CHECK_EQ(guest_paged_map(paged, 2 * CHUNK, 2 * CHUNK, RW), 0);
    CHECK_EQ(takes, 0);
    CHECK_EQ(paged->slot[2], (uintptr_t)zero);
    CHECK_EQ(paged->load[3], (uintptr_t)zero);
    CHECK_EQ(paged->store[2], 0);
    CHECK(copy_bits(paged, 2));
    CHECK_EQ(paged->slot[1], 0);
    unsigned char in[300], out[300];
    CHECK_EQ(guest_copy_in(&a.memory, 2 * CHUNK + 10, in, sizeof in), 0);
    CHECK(all_zero(in, sizeof in));
    CHECK_EQ(takes, 0);
    // A write by the interpreter's rule says no: the host's to make.
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + 8, 8, RW), 0);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + 8, 8, GUEST_WINDOW_PAGE_READ), (uintptr_t)zero + 8);

    // The first write: chunk 2 its own (one copy), chunk 3 still zeroes.
    unsigned char seven = 7;
    CHECK_EQ(paged->moves, 0);
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 5, &seven, 1), 0);
    CHECK_EQ(takes, 1);
    CHECK_EQ(paged->moves, 1); // who read of the chunk of zeroes must look again
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 5, &seven, 1), 0);
    CHECK_EQ(paged->moves, 1);
    CHECK(paged->slot[2] != (uintptr_t)zero);
    CHECK_EQ(paged->store[2], paged->slot[2]);
    CHECK(!copy_bits(paged, 2));
    CHECK_EQ(((unsigned char *)paged->slot[2])[5], 7);
    CHECK_EQ(paged->slot[3], (uintptr_t)zero);
    CHECK(all_zero(zero, CHUNK));
    CHECK_EQ(guest_window_paged_access(w, 3 * CHUNK - 4, 4, RW), paged->slot[2] + CHUNK - 4);

    // A page read-only: chunk 2 is mixed, its store entry 0; the page's own access says so.
    guest_paged_protect(paged, 2 * CHUNK + PAGE, PAGE, GUEST_WINDOW_PAGE_READ);
    CHECK_EQ(paged->store[2], 0);
    CHECK_EQ(paged->load[2], paged->slot[2]);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + PAGE + 8, 8, GUEST_WINDOW_PAGE_WRITE), 0);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + 8, 8, GUEST_WINDOW_PAGE_WRITE), paged->slot[2] + 8);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + PAGE - 4, 8, GUEST_WINDOW_PAGE_WRITE), 0);
    guest_paged_protect(paged, 2 * CHUNK + PAGE, PAGE, RW);
    CHECK_EQ(paged->store[2], paged->slot[2]);

    // PROT_NONE keeps the chunk and the bytes; both entries 0.
    uintptr_t two = paged->slot[2];
    guest_paged_protect(paged, 2 * CHUNK, CHUNK, 0);
    CHECK_EQ(paged->load[2], 0);
    CHECK_EQ(paged->slot[2], two);
    guest_paged_protect(paged, 2 * CHUNK, CHUNK, RW);
    CHECK_EQ(((unsigned char *)two)[5], 7);

    // Core's copies across chunks that are not next to each other on the host: chunks 3 and 4 its own
    // by the write, apart.
    CHECK_EQ(guest_paged_map(paged, 4 * CHUNK, CHUNK, RW), 0);
    for (int i = 0; i < 300; ++i) out[i] = (unsigned char)i;
    CHECK_EQ(guest_copy_out(&a.memory, 4 * CHUNK - 150, out, sizeof out), 0);
    CHECK(paged->slot[4] != paged->slot[3] + CHUNK);
    CHECK_EQ(guest_window_piece(w, 4 * CHUNK - 10, 100), 10);
    CHECK_EQ(((unsigned char *)paged->slot[4])[0], 150);
    CHECK_EQ(((unsigned char *)paged->slot[3])[CHUNK - 1], 149);
    CHECK_EQ(guest_copy_in(&a.memory, 4 * CHUNK - 150, in, sizeof in), 0);
    CHECK(!memcmp(in, out, sizeof in));
    CHECK_EQ(guest_memory_piece_prefix(&a.memory, (GuestAddress){4 * CHUNK - 150}, 300, GUEST_WRITE), 150);
    CHECK(!guest_memory_span(&a.memory, 4 * CHUNK - 150, 300));
    char name[16];
    memcpy((unsigned char *)paged->slot[3] + CHUNK - 3, "abc", 3);
    memcpy((unsigned char *)paged->slot[4], "de", 3);
    CHECK_EQ(guest_copy_string(&a.memory, 4 * CHUNK - 3, name, sizeof name), 0);
    CHECK(!strcmp(name, "abcde"));
    guest_memory_fill(&a.memory, 4 * CHUNK - 2, 0x55, 4);
    CHECK_EQ(((unsigned char *)paged->slot[3])[CHUNK - 1], 0x55);
    CHECK_EQ(((unsigned char *)paged->slot[4])[1], 0x55);
    CHECK_EQ(takes, 3);

    // A fork: the child shares chunks 2..4 (and nothing is copied); either's write copies the chunk.
    Space b;
    space_init(&b, 2 * CHUNK, 3 * CHUNK);
    CHECK_EQ(guest_paged_map(&b.paged, 2 * CHUNK, 3 * CHUNK, RW), 0);
    CHECK_EQ(guest_paged_fork(&b.paged, paged, 2 * CHUNK, 3 * CHUNK), 0);
    CHECK_EQ(takes, 3);
    CHECK_EQ(b.paged.slot[2], paged->slot[2]);
    CHECK_EQ(paged->store[2], 0);
    CHECK_EQ(b.paged.store[2], 0);
    CHECK(copy_bits(paged, 2) && copy_bits(&b.paged, 2));
    CHECK_EQ(guest_copy_in(&b.memory, 4 * CHUNK - 150, in, 300), 0);
    CHECK_EQ(guest_copy_in(&a.memory, 4 * CHUNK - 150, out, 300), 0);
    CHECK(!memcmp(in, out, 300));
    unsigned char nine = 9;
    uint64_t moves = paged->moves;
    CHECK_EQ(guest_copy_out(&b.memory, 2 * CHUNK + 5, &nine, 1), 0); // the child's write
    CHECK_EQ(takes, 4);
    CHECK_EQ(b.paged.moves, 1);
    CHECK(b.paged.slot[2] != paged->slot[2]);
    CHECK_EQ(((unsigned char *)paged->slot[2])[5], 7);
    CHECK_EQ(((unsigned char *)b.paged.slot[2])[5], 9);
    // The parent holds its chunk 2 alone again: its write copies nothing.
    CHECK_EQ(paged->store[2], 0); // until something writes
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 6, &nine, 1), 0);
    CHECK_EQ(takes, 4);
    CHECK_EQ(paged->moves, moves);
    CHECK_EQ(paged->store[2], paged->slot[2]);
    // A mapping of zeroes over part of a shared chunk: the child's own copy, cleared there; the
    // parent's bytes as they were.
    CHECK_EQ(guest_paged_map(&b.paged, 3 * CHUNK, PAGE, RW), 0);
    CHECK_EQ(takes, 5);
    CHECK(b.paged.slot[3] != paged->slot[3]);
    CHECK(all_zero((unsigned char *)b.paged.slot[3], PAGE));
    CHECK_EQ(((unsigned char *)paged->slot[3])[CHUNK - 1], 0x55);
    CHECK_EQ(((unsigned char *)b.paged.slot[3])[CHUNK - 1], 0x55);
    // MADV_DONTNEED of a whole chunk of its own: the chunk of zeroes again, the chunk given back.
    int given = gives;
    CHECK_EQ(guest_paged_zero(&b.paged, 2 * CHUNK, CHUNK), 0);
    CHECK_EQ(b.paged.slot[2], (uintptr_t)zero);
    CHECK_EQ(gives, given + 1);
    guest_paged_clear(&b.paged);
    guest_paged_destroy(&b.paged);
    free(b.tables);

    // A fork whose child has a page of its own in a chunk (outside what is copied): a copy of the part.
    space_init(&b, 2 * CHUNK, 3 * CHUNK);
    CHECK_EQ(guest_paged_map(&b.paged, 2 * CHUNK, PAGE, RW), 0); // the child's own page
    CHECK_EQ(guest_copy_out(&b.memory, 2 * CHUNK, &nine, 1), 0);
    CHECK_EQ(guest_paged_map(&b.paged, 2 * CHUNK + PAGE, CHUNK - PAGE, RW), 0);
    CHECK_EQ(guest_paged_fork(&b.paged, paged, 2 * CHUNK + PAGE, CHUNK - PAGE), 0);
    CHECK(b.paged.slot[2] != paged->slot[2]);
    CHECK_EQ(((unsigned char *)b.paged.slot[2])[0], 9);
    CHECK_EQ(((unsigned char *)b.paged.slot[2])[PAGE], ((unsigned char *)paged->slot[2])[PAGE]);
    guest_paged_clear(&b.paged);
    guest_paged_destroy(&b.paged);
    free(b.tables);

    // Half a chunk unmapped: the chunk stays, mixed; the rest unmapped: back to the host.
    given = gives;
    guest_paged_unmap(paged, 4 * CHUNK, CHUNK / 2);
    CHECK(paged->slot[4] != 0);
    CHECK_EQ(paged->load[4], 0);
    guest_paged_unmap(paged, 4 * CHUNK + CHUNK / 2, CHUNK / 2);
    CHECK_EQ(paged->slot[4], 0);
    CHECK_EQ(gives, given + 1);

    // Out of memory: mapping still works (zeroes), a write that needs a copy does not: a system call's
    // check is short (-EFAULT), and a mapping over part of a chunk not its own fails, changing nothing.
    limit = takes - gives;
    CHECK_EQ(guest_paged_map(paged, 10 * CHUNK, 8 * CHUNK, RW), 0);
    a.region = (GuestRegion){.start = {2 * CHUNK}, .size = 16 * CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    CHECK_EQ(guest_memory_prefix(&a.memory, (GuestAddress){11 * CHUNK}, 16, GUEST_WRITE), 0);
    CHECK_EQ(guest_memory_prefix(&a.memory, (GuestAddress){11 * CHUNK}, 16, GUEST_READ), 16);
    CHECK_EQ(guest_memory_own(&a.memory, 11 * CHUNK, 16), -LINUX_ENOMEM);
    CHECK_EQ(paged->slot[11], (uintptr_t)zero);
    limit = POOL;

    // Everything gone: every chunk back, the tables zero again.
    check_extents(w, 3 * PAGE), check_extents(w, 2 * CHUNK);
    guest_paged_clear(paged);
    CHECK_EQ(takes, gives);
    CHECK(all_zero(a.tables, guest_paged_table_bytes(SHIFT, SPACE)));


    // Shared memory: its chunks from the start, written in place; a fork's child holds the same ones,
    // and what one writes the other reads. The last to unmap gives them back.
    const unsigned SHARE = RW | GUEST_PAGED_SHARED;
    int took = takes;
    CHECK_EQ(guest_paged_map(paged, 2 * CHUNK, 2 * CHUNK, SHARE), 0);
    CHECK_EQ(takes, took + 2);
    CHECK_EQ(paged->store[2], paged->slot[2]);
    CHECK(!copy_bits(paged, 2));
    space_init(&b, 2 * CHUNK, 2 * CHUNK);
    CHECK_EQ(guest_paged_share(&b.paged, paged, 2 * CHUNK, 2 * CHUNK, RW), 0);
    CHECK_EQ(b.paged.slot[3], paged->slot[3]);
    CHECK_EQ(b.paged.store[3], b.paged.slot[3]);
    CHECK_EQ(paged->store[3], paged->slot[3]);
    CHECK_EQ(guest_copy_out(&b.memory, 3 * CHUNK + 1, &nine, 1), 0);
    CHECK_EQ(((unsigned char *)paged->slot[3])[1], 9);
    CHECK_EQ(takes, took + 2);
    // Read-only and back: still shared memory, written in place.
    guest_paged_protect(&b.paged, 3 * CHUNK, CHUNK, GUEST_WINDOW_PAGE_READ);
    guest_paged_protect(&b.paged, 3 * CHUNK, CHUNK, RW);
    CHECK_EQ(b.paged.store[3], b.paged.slot[3]);
    // Moved while the other holds it: a chunk over itself, still shared.
    CHECK_EQ(guest_paged_map(&b.paged, 8 * CHUNK, CHUNK, SHARE), 0);
    uintptr_t three = paged->slot[3];
    CHECK_EQ(guest_paged_move(&b.paged, 3 * CHUNK, 8 * CHUNK, CHUNK), 0);
    CHECK_EQ(b.paged.slot[8], three);
    CHECK_EQ(b.paged.store[8], three);
    guest_paged_unmap(&b.paged, 3 * CHUNK, CHUNK);
    // A private page over part of it, while the other holds it (guest_paged_apart.h): the rest stays
    // the shared chunk's, apart; the chunk's slot is the private page's, the entries 0, and accesses
    // go by the pages.
    CHECK_EQ(guest_paged_map(&b.paged, 8 * CHUNK, PAGE, RW), 0);
    CHECK_EQ(b.paged.slot[8], (uintptr_t)zero);
    CHECK_EQ(b.paged.load[8], 0);
    CHECK_EQ(b.paged.store[8], 0);
    CHECK(b.paged.pages[8 * (CHUNK / PAGE) + 1] & GUEST_WINDOW_PAGE_APART);
    CHECK(!(b.paged.pages[8 * (CHUNK / PAGE)] & GUEST_WINDOW_PAGE_APART));
    const GuestWindow *bw = &b.paged.view;
    CHECK_EQ(guest_window_paged_host(bw, 8 * CHUNK + PAGE + 1), three + PAGE + 1);
    CHECK_EQ(guest_window_paged_access(bw, 8 * CHUNK + 2 * PAGE - 4, 8, RW), 0); // across two pages apart
    check_extents(bw, CHUNK);
    CHECK_EQ(guest_window_paged_access(bw, 8 * CHUNK + 2 * PAGE, 8, RW), three + 2 * PAGE);
    CHECK_EQ(guest_window_piece(bw, 8 * CHUNK + PAGE, 3 * PAGE), 3 * PAGE); // together on the host
    CHECK_EQ(guest_window_piece(bw, 8 * CHUNK + PAGE - 8, 3 * PAGE), 8);
    b.region = (GuestRegion){.start = {8 * CHUNK}, .size = 8 * CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    for (int i = 0; i < 300; ++i) out[i] = (unsigned char)(i * 3 + 1);
    CHECK_EQ(guest_copy_out(&b.memory, 8 * CHUNK + PAGE - 150, out, sizeof out), 0); // the private page, then shared
    CHECK_EQ(((unsigned char *)three)[PAGE], out[150]);
    CHECK_EQ(((unsigned char *)paged->slot[3])[PAGE + 149], out[299]);
    CHECK_EQ(guest_copy_in(&b.memory, 8 * CHUNK + PAGE - 150, in, sizeof in), 0);
    CHECK(!memcmp(in, out, sizeof in));
    CHECK(b.paged.slot[8] != (uintptr_t)zero); // the private page written: a chunk of the child's own
    CHECK_EQ(((unsigned char *)b.paged.slot[8])[PAGE - 150], out[0]);
    // Moved to another place in another chunk, between that chunk's private pages: apart there too,
    // still the other's bytes; the old place the window's own memory (the caller unmaps it).
    CHECK_EQ(guest_paged_map(&b.paged, 12 * CHUNK, CHUNK, RW), 0);
    CHECK_EQ(guest_paged_map(&b.paged, 12 * CHUNK + 3 * PAGE, 2 * PAGE, SHARE), 0);
    CHECK(b.paged.pages[12 * (CHUNK / PAGE) + 3] & GUEST_WINDOW_PAGE_APART); // new shared memory, apart
    CHECK_EQ(guest_paged_move(&b.paged, 8 * CHUNK + PAGE, 12 * CHUNK + 3 * PAGE, 2 * PAGE), 0);
    guest_paged_unmap(&b.paged, 8 * CHUNK + PAGE, 2 * PAGE);
    CHECK_EQ(guest_window_paged_host(bw, 12 * CHUNK + 3 * PAGE), three + PAGE);
    CHECK_EQ(guest_window_paged_host(bw, 12 * CHUNK + 4 * PAGE + 7), three + 2 * PAGE + 7);
    CHECK_EQ(b.paged.store[12], 0);
    // A fork of the window: the child has the pages apart as well, the same bytes.
    Space c;
    space_init(&c, 12 * CHUNK, CHUNK);
    CHECK_EQ(guest_paged_map(&c.paged, 12 * CHUNK, 3 * PAGE, RW), 0);
    CHECK_EQ(guest_paged_fork(&c.paged, &b.paged, 12 * CHUNK, 3 * PAGE), 0);
    CHECK_EQ(guest_paged_share(&c.paged, &b.paged, 12 * CHUNK + 3 * PAGE, 2 * PAGE, RW), 0);
    CHECK_EQ(guest_window_paged_host(&c.paged.view, 12 * CHUNK + 4 * PAGE), three + 2 * PAGE);
    CHECK_EQ(c.paged.slot[12], b.paged.slot[12]); // the private pages copied on write, as any
    CHECK(copy_bits(&c.paged, 12));
    guest_paged_clear(&c.paged);
    CHECK(!c.paged.apart);
    CHECK(all_zero(c.tables, guest_paged_table_bytes(SHIFT, SPACE)));
    guest_paged_destroy(&c.paged);
    free(c.tables);
    check_extents(w, 3 * PAGE), check_extents(w, 2 * CHUNK);
    guest_paged_clear(paged);
    CHECK(holders[number(three)] > 0); // the pages apart of b hold it
    guest_paged_clear(&b.paged);
    CHECK(!b.paged.apart);
    CHECK_EQ(takes, gives);
    guest_paged_destroy(&b.paged);
    free(b.tables);

    // mremap's move: a chunk the mapping has alone, at the same place in its chunk, goes over itself
    // (nothing copied); to another place in its chunk the bytes are copied.
    CHECK_EQ(guest_paged_map(paged, 2 * CHUNK, 2 * CHUNK, RW), 0);
    for (int i = 0; i < 300; ++i) out[i] = (unsigned char)(i * 7);
    CHECK_EQ(guest_copy_out(&a.memory, 3 * CHUNK - 150, out, sizeof out), 0);
    uintptr_t second = paged->slot[3];
    took = takes;
    CHECK_EQ(guest_paged_map(paged, 8 * CHUNK, 2 * CHUNK, RW), 0);
    CHECK_EQ(guest_paged_move(paged, 2 * CHUNK, 8 * CHUNK, 2 * CHUNK), 0);
    CHECK_EQ(takes, took);
    CHECK_EQ(paged->slot[9], second);
    CHECK_EQ(paged->slot[3], (uintptr_t)zero);
    CHECK_EQ(paged->store[9], second);
    guest_paged_unmap(paged, 2 * CHUNK, 2 * CHUNK);
    a.region = (GuestRegion){.start = {8 * CHUNK}, .size = 8 * CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    CHECK_EQ(guest_copy_in(&a.memory, 9 * CHUNK - 150, in, sizeof in), 0);
    CHECK(!memcmp(in, out, sizeof in));
    CHECK_EQ(guest_paged_map(paged, 12 * CHUNK + PAGE, 2 * CHUNK, RW), 0);
    CHECK_EQ(guest_paged_move(paged, 8 * CHUNK, 12 * CHUNK + PAGE, 2 * CHUNK), 0);
    guest_paged_unmap(paged, 8 * CHUNK, 2 * CHUNK);
    CHECK_EQ(guest_copy_in(&a.memory, 13 * CHUNK + PAGE - 150, in, sizeof in), 0);
    CHECK(!memcmp(in, out, sizeof in));
    check_extents(w, 3 * PAGE), check_extents(w, 2 * CHUNK);
    guest_paged_clear(paged);
    CHECK_EQ(takes, gives);

    // A file's bytes borrowed: read in place, no chunk taken; the first write copies the chunk whole;
    // unmapped, nothing goes back (they were never the pool's). A fork shares them as they are.
    unsigned char *file = aligned_alloc(PAGE, CHUNK);
    for (int i = 0; i < CHUNK; ++i) file[i] = (unsigned char)(i * 13 + 1);
    took = takes;
    CHECK_EQ(guest_paged_map(paged, 2 * CHUNK, CHUNK, RW), 0);
    guest_paged_borrow(paged, 2 * CHUNK, (uintptr_t)file);
    CHECK_EQ(paged->load[2], (uintptr_t)file);
    CHECK_EQ(paged->store[2], 0);
    CHECK(copy_bits(paged, 2));
    CHECK_EQ(takes, took);
    space_init(&b, 2 * CHUNK, CHUNK);
    CHECK_EQ(guest_paged_map(&b.paged, 2 * CHUNK, CHUNK, RW), 0);
    CHECK_EQ(guest_paged_fork(&b.paged, paged, 2 * CHUNK, CHUNK), 0);
    CHECK_EQ(b.paged.slot[2], (uintptr_t)file);
    a.region = (GuestRegion){.start = {2 * CHUNK}, .size = CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    CHECK_EQ(guest_copy_in(&a.memory, 2 * CHUNK + 1000, in, sizeof in), 0);
    CHECK(!memcmp(in, file + 1000, sizeof in));
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 5, &nine, 1), 0);
    CHECK_EQ(takes, took + 1);
    CHECK(paged->slot[2] != (uintptr_t)file);
    CHECK_EQ(((unsigned char *)paged->slot[2])[5], 9);
    CHECK_EQ(((unsigned char *)paged->slot[2])[CHUNK - 1], file[CHUNK - 1]);
    CHECK_EQ(file[5], (unsigned char)(5 * 13 + 1));
    CHECK_EQ(b.paged.slot[2], (uintptr_t)file); // the child still reads the file's
    given = gives;
    guest_paged_clear(&b.paged);
    CHECK_EQ(gives, given);
    check_extents(w, 3 * PAGE), check_extents(w, 2 * CHUNK);
    guest_paged_clear(paged);
    CHECK_EQ(takes, gives);
    CHECK(all_zero(a.tables, guest_paged_table_bytes(SHIFT, SPACE)));
    guest_paged_destroy(&b.paged);
    free(b.tables);
    free(file);

    // Event-driven read-only chunk deduplication on mprotect(RW -> RO) + COW split on re-write.
    host.dedup_ro = mock_dedup_ro;
    memset(ro_indexed, 0, sizeof ro_indexed);
    CHECK_EQ(guest_paged_map(paged, 2 * CHUNK, CHUNK, RW), 0);
    space_init(&b, 4 * CHUNK, CHUNK);
    CHECK_EQ(guest_paged_map(&b.paged, 4 * CHUNK, CHUNK, RW), 0);
    a.region = (GuestRegion){.start = {2 * CHUNK}, .size = CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char pat[128];
    for (int i = 0; i < 128; ++i) pat[i] = (unsigned char)(0xA5 ^ (i * 3));
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 64, pat, sizeof pat), 0);
    CHECK_EQ(guest_copy_out(&b.memory, 4 * CHUNK + 64, pat, sizeof pat), 0);
    CHECK(paged->slot[2] != b.paged.slot[4]);
    uintptr_t first_chunk = paged->slot[2];
    given = gives;
    guest_paged_protect(paged, 2 * CHUNK, CHUNK, GUEST_WINDOW_PAGE_READ);
    CHECK_EQ(paged->slot[2], first_chunk);
    guest_paged_protect(&b.paged, 4 * CHUNK, CHUNK, GUEST_WINDOW_PAGE_READ);
    // Identical RO chunk in b deduplicated onto a's chunk, and b's duplicate immediately freed.
    CHECK_EQ(b.paged.slot[4], first_chunk);
    CHECK_EQ(holders[number(first_chunk)], 2);
    CHECK_EQ(gives, given + 1);
    CHECK(copy_bits(&b.paged, 4));
    // Re-protecting a to RW and writing triggers COW without corrupting b.
    guest_paged_protect(paged, 2 * CHUNK, CHUNK, RW);
    CHECK(copy_bits(paged, 2));
    CHECK_EQ(paged->store[2], 0);
    unsigned char mod = 0x42;
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 64, &mod, 1), 0);
    CHECK(paged->slot[2] != first_chunk);
    CHECK_EQ(b.paged.slot[4], first_chunk);
    CHECK_EQ(((unsigned char *)b.paged.slot[4])[64], pat[0]);
    CHECK_EQ(((unsigned char *)paged->slot[2])[64], mod);
    // The other way round: a comes to hold b's chunk, which b does not hear of. A page of it that b
    // clears is b's alone.
    CHECK_EQ(guest_copy_out(&a.memory, 2 * CHUNK + 64, pat, 1), 0);
    guest_paged_protect(&b.paged, 4 * CHUNK, CHUNK, GUEST_WINDOW_PAGE_READ);
    guest_paged_protect(paged, 2 * CHUNK, CHUNK, GUEST_WINDOW_PAGE_READ);
    CHECK_EQ(paged->slot[2], b.paged.slot[4]);
    CHECK_EQ(guest_paged_zero(&b.paged, 4 * CHUNK, PAGE), 0);
    CHECK(paged->slot[2] != b.paged.slot[4]);
    CHECK_EQ(((unsigned char *)b.paged.slot[4])[64], 0);
    CHECK_EQ(((unsigned char *)paged->slot[2])[64], pat[0]);
    // On another thread, between b's question whether its chunk is its alone and the news that b
    // writes it: b writes a copy.
    uintptr_t raced = b.paged.slot[4];
    held_before_dirty = raced;
    guest_paged_protect(&b.paged, 4 * CHUNK, CHUNK, RW);
    CHECK_EQ(held_before_dirty, 0);
    CHECK_EQ(b.paged.store[4], 0);
    CHECK(copy_bits(&b.paged, 4));
    CHECK_EQ(guest_paged_own(&b.paged, 4 * CHUNK, CHUNK), CHUNK);
    CHECK(b.paged.slot[4] != raced);
    CHECK_EQ(b.paged.store[4], b.paged.slot[4]);
    give(NULL, raced); // the other window's
    guest_paged_clear(&b.paged);
    check_extents(w, 3 * PAGE), check_extents(w, 2 * CHUNK);
    guest_paged_clear(paged);
    CHECK_EQ(takes, gives);
    guest_paged_destroy(&b.paged);
    free(b.tables);
    host.dedup_ro = NULL;

    guest_paged_destroy(&a.paged);
    free(a.tables);
    free(zero);
    free(pool);
    return check_result();
}
