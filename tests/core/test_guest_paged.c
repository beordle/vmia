// A paged guest window (arch/window.h; core/mm/guest_paged.h): the tables as mappings come and go
// (slots taken and given back, the translated code's entries from each chunk's pages, zero again
// once everything is unmapped), the pieces of guest memory that lie on the host in one piece, and
// core's copies across chunks that do not (core/guest.h, guest_memory_read and the rest).

#include "check.h"
#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"

#include <stdlib.h>
#include <string.h>

enum { SHIFT = 16, CHUNK = 1 << SHIFT, PAGE = 4096, SPACE = 64 * CHUNK, POOL = 8 };

// The host: POOL chunks, handed out from the last down, so that guest chunks next to each other are
// not next to each other on the host (and the other way round: chunk 1 lies right below chunk 0).
static unsigned char *pool;
static int taken[POOL], takes, gives;

static uintptr_t take(void *context) {
    (void)context;
    for (int i = POOL - 1; i >= 0; --i)
        if (!taken[i]) {
            taken[i] = 1;
            ++takes;
            return (uintptr_t)(pool + (size_t)i * CHUNK);
        }
    return 0;
}

static void give(void *context, uintptr_t chunk) {
    (void)context;
    taken[(chunk - (uintptr_t)pool) / CHUNK] = 0;
    ++gives;
}

static const GuestPagedHost host = {take, give, NULL};

static int all_zero(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i]) return 0;
    return 1;
}

int main(void) {
    pool = aligned_alloc(CHUNK, (size_t)POOL * CHUNK);
    size_t table_bytes = guest_paged_table_bytes(SHIFT, SPACE);
    unsigned char *tables = aligned_alloc(8, table_bytes);
    memset(tables, 0, table_bytes);
    GuestPaged paged;
    guest_paged_init(&paged, &host, SHIFT, SPACE, tables);
    const GuestWindow *w = &paged.view;
    const unsigned RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;

    // Two chunks mapped whole, readable and writable: a slot each, both tables' entries theirs.
    CHECK_EQ(guest_paged_map(&paged, 2 * CHUNK, 2 * CHUNK, RW), 0);
    CHECK_EQ(takes, 2);
    CHECK(paged.slot[2] && paged.slot[3] && paged.slot[2] != paged.slot[3]);
    CHECK_EQ(paged.load[2], paged.slot[2]);
    CHECK_EQ(paged.store[3], paged.slot[3]);
    CHECK_EQ(paged.slot[1], 0);
    CHECK_EQ(guest_window_host(w, 2 * CHUNK + 5), paged.slot[2] + 5);
    CHECK_EQ(guest_window_host(w, CHUNK), 0);
    // Chunk 3's slot lies right below chunk 2's: one piece each.
    CHECK_EQ(guest_window_piece(w, 2 * CHUNK + 100, CHUNK), CHUNK - 100);
    CHECK_EQ(guest_window_paged_access(w, 3 * CHUNK - 2, 4, GUEST_WINDOW_PAGE_READ), 0); // runs into chunk 3
    CHECK_EQ(guest_window_paged_access(w, 3 * CHUNK - 4, 4, RW), paged.slot[2] + CHUNK - 4);

    // A page read-only: chunk 2 is mixed, its store entry 0; the page's own access says so.
    guest_paged_protect(&paged, 2 * CHUNK + PAGE, PAGE, GUEST_WINDOW_PAGE_READ);
    CHECK_EQ(paged.store[2], 0);
    CHECK_EQ(paged.load[2], paged.slot[2]);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + PAGE + 8, 8, GUEST_WINDOW_PAGE_WRITE), 0);
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + 8, 8, GUEST_WINDOW_PAGE_WRITE), paged.slot[2] + 8);
    // Across the page boundary into it: no.
    CHECK_EQ(guest_window_paged_access(w, 2 * CHUNK + PAGE - 4, 8, GUEST_WINDOW_PAGE_WRITE), 0);
    guest_paged_protect(&paged, 2 * CHUNK + PAGE, PAGE, RW);
    CHECK_EQ(paged.store[2], paged.slot[2]);

    // PROT_NONE keeps the slot and the bytes; both entries 0.
    unsigned char *bytes = (unsigned char *)paged.slot[3];
    bytes[7] = 42;
    guest_paged_protect(&paged, 3 * CHUNK, CHUNK, 0);
    CHECK_EQ(paged.load[3], 0);
    CHECK_EQ(paged.store[3], 0);
    CHECK_EQ(paged.slot[3], (uintptr_t)bytes);
    guest_paged_protect(&paged, 3 * CHUNK, CHUNK, RW);
    CHECK_EQ(bytes[7], 42);

    // Core's copies across chunks that are not next to each other on the host: chunk 4 is mapped,
    // its slot below chunk 3's, so that 3 and 4 are two pieces.
    CHECK_EQ(guest_paged_map(&paged, 4 * CHUNK, CHUNK, RW), 0);
    CHECK(paged.slot[4] != paged.slot[3] + CHUNK);
    CHECK_EQ(guest_window_piece(w, 4 * CHUNK - 10, 100), 10);
    GuestRegion region = {.start = {2 * CHUNK}, .size = 3 * CHUNK, .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = PAGE, .window = w};
    unsigned char out[300], in[300];
    for (int i = 0; i < 300; ++i) out[i] = (unsigned char)i;
    CHECK_EQ(guest_copy_out(&memory, 4 * CHUNK - 150, out, sizeof out), 0);
    CHECK_EQ(((unsigned char *)paged.slot[4])[0], 150);
    CHECK_EQ(((unsigned char *)paged.slot[3])[CHUNK - 1], 149);
    CHECK_EQ(guest_copy_in(&memory, 4 * CHUNK - 150, in, sizeof in), 0);
    CHECK(!memcmp(in, out, sizeof in));
    CHECK_EQ(guest_memory_prefix(&memory, (GuestAddress){4 * CHUNK - 150}, 300, GUEST_WRITE), 300);
    CHECK_EQ(guest_memory_piece_prefix(&memory, (GuestAddress){4 * CHUNK - 150}, 300, GUEST_WRITE), 150);
    CHECK(!guest_memory_span(&memory, 4 * CHUNK - 150, 300));
    char name[16];
    memcpy((unsigned char *)paged.slot[3] + CHUNK - 3, "abc", 3);
    memcpy((unsigned char *)paged.slot[4], "de", 3);
    CHECK_EQ(guest_copy_string(&memory, 4 * CHUNK - 3, name, sizeof name), 0);
    CHECK(!strcmp(name, "abcde"));
    guest_memory_fill(&memory, 4 * CHUNK - 2, 0x55, 4);
    CHECK_EQ(((unsigned char *)paged.slot[3])[CHUNK - 1], 0x55);
    CHECK_EQ(((unsigned char *)paged.slot[4])[1], 0x55);

    // Half a chunk unmapped: the chunk stays, mixed; the rest unmapped: back to the host.
    guest_paged_unmap(&paged, 4 * CHUNK, CHUNK / 2);
    CHECK(paged.slot[4] != 0);
    CHECK_EQ(paged.load[4], 0);
    guest_paged_unmap(&paged, 4 * CHUNK + CHUNK / 2, CHUNK / 2);
    CHECK_EQ(paged.slot[4], 0);
    CHECK_EQ(gives, 1);

    // Out of chunks: ENOMEM, and the chunks taken for it back.
    int before = takes - gives;
    CHECK_EQ(guest_paged_map(&paged, 10 * CHUNK, 8 * CHUNK, RW), -LINUX_ENOMEM);
    CHECK_EQ(takes - gives, before);
    CHECK_EQ(paged.slot[10], 0);

    // Everything gone: every chunk back, the tables zero again.
    guest_paged_clear(&paged);
    CHECK_EQ(takes, gives);
    CHECK(all_zero(tables, table_bytes));

    free(tables);
    free(pool);
    return check_result();
}
