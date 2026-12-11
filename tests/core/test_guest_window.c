// The host's side of a chunked guest window (core/mm/guest_window.h), on this host's memory: the
// tables made a page at a time, both as the window gives slots and as a read of a page not made
// yet faults (guest_window_table_fault, from a SIGSEGV handler, as a host's is), the slots where the
// window puts them, and the pieces that lie on the host in one piece.

#include "check.h"
#include "core/mm/guest_window.h"

#include <signal.h>
#include <sched.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { SHIFT = 24 };
static const uint64_t CHUNK = UINT64_C(1) << SHIFT;
static const uint64_t HOST_LIMIT = UINT64_C(1) << GUEST_WINDOW_HOST_BITS;
static uint64_t rejected_bytes;
static uintptr_t crossing_candidate;

static uintptr_t reserve(uint64_t size, uint64_t alignment) {
    // For the first arena reservation, simulate a host that chose a range crossing the limit.
    if (alignment == CHUNK && crossing_candidate && !rejected_bytes) return crossing_candidate;
    size_t span = (size_t)(size + alignment);
    unsigned char *at = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (at == MAP_FAILED) return 0;
    uintptr_t start = ((uintptr_t)at + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (start > (uintptr_t)at) munmap(at, start - (uintptr_t)at);
    if ((uintptr_t)at + span > start + size) munmap((void *)(start + size), (uintptr_t)at + span - (start + size));
    return start;
}
static int reserve_at(uintptr_t at, uint64_t size) {
    void *got = mmap((void *)at, (size_t)size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == (void *)at) return 0;
    if (got != MAP_FAILED) munmap(got, (size_t)size);
    return -1;
}
static void *zeroed(uint64_t size) {
    void *at = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return at == MAP_FAILED ? NULL : at;
}
static size_t pages_made;
static void make_page(uintptr_t at, size_t size, int64_t fill) {
    int64_t *fresh = zeroed(size);
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    mremap(fresh, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)at);
    ++pages_made;
}
static void yield(void) { sched_yield(); }
static uint64_t released_bytes;
static void release(uintptr_t at, uint64_t size) {
    if (at == crossing_candidate) {
        rejected_bytes += size;
        return;
    }
    munmap((void *)at, (size_t)size);
    released_bytes += size;
}

// Slots four chunks of the guest's at a time.
static GuestWindowHost host = {.reserve = reserve, .reserve_at = reserve_at, .zeroed = zeroed,
                               .make_page = make_page, .yield = yield, .release = release,
                               .group_bytes = 4 * (UINT64_C(1) << SHIFT)};
static GuestWindowTables window;

static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)context;
    if (guest_window_table_fault(&window, (uintptr_t)info->si_addr)) return;
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigaction(signal, &action, NULL);
}

static int count_piece(void *host_address, uint64_t guest, uint64_t size, void *context) {
    (void)host_address, (void)guest, (void)size;
    ++*(int *)context;
    return 0;
}

int main(void) {
    host.page_size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    const uint64_t arena = 4 * CHUNK;
    crossing_candidate = (uintptr_t)(HOST_LIMIT - CHUNK);
    CHECK_EQ(guest_window_chunked_init(&window, &host, SHIFT, arena), 0);
    CHECK_EQ(rejected_bytes, arena + CHUNK);
    crossing_candidate = 0;
    const GuestWindow *view = &window.view;

    // The arena, and the chunk after it, in one piece from the start; only their pages are made.
    size_t made = pages_made;
    CHECK(made > 0 && made <= 4);
    CHECK_EQ(guest_window_piece(view, 0x10000, 5 * CHUNK), 5 * CHUNK - 0x10000);
    uintptr_t at_zero = guest_window_host(view, 0);
    CHECK(at_zero < HOST_LIMIT && arena + CHUNK <= HOST_LIMIT - at_zero);
    CHECK_EQ(guest_window_host(view, 3 * CHUNK + 5), at_zero + 3 * CHUNK + 5);
    CHECK_EQ(guest_window_guest(view, at_zero + 3 * CHUNK + 5), 3 * CHUNK + 5);
    CHECK(guest_window_holds(view, at_zero + 4 * CHUNK));
    // A chunk the host holds nothing for: no canonical address, and C reads made no page.
    uint64_t high = UINT64_C(0x6ffff0000000);
    CHECK((uint64_t)guest_window_host(view, high) >> 47);
    CHECK_EQ(pages_made, made);

    // Translated code's read of a page not made: it faults, the page is made, the read goes again.
    uint64_t far_chunk = (UINT64_C(1) << (47 - SHIFT)) - 1;
    volatile const int64_t *entry = &view->delta[far_chunk];
    CHECK_EQ(*entry, GUEST_WINDOW_NO_CHUNK);
    CHECK_EQ(pages_made, made + 1);

    // Slots for a mapping high in the space: its group of four chunks in one piece, and the one after.
    CHECK_EQ(guest_window_give_slots(&window, high + CHUNK, CHUNK), 0);
    CHECK_EQ(guest_window_piece(view, high, 5 * CHUNK), 5 * CHUNK);
    CHECK_EQ(guest_window_guest(view, guest_window_host(view, high + CHUNK + 7)), high + CHUNK + 7);
    uintptr_t run = guest_window_host(view, high);
    // The next group: right after them where the host has room (here, mostly), else apart.
    CHECK_EQ(guest_window_give_slots(&window, high + 6 * CHUNK, CHUNK), 0);
    CHECK_EQ(guest_window_host(view, high + 4 * CHUNK), run + 4 * CHUNK);
    CHECK_EQ(guest_window_guest(view, guest_window_host(view, high + 6 * CHUNK + 9)), high + 6 * CHUNK + 9);
    // Slots given stay: asking again changes nothing.
    CHECK_EQ(guest_window_give_slots(&window, high, 5 * CHUNK), 0);
    CHECK_EQ(guest_window_host(view, high), run);
    // Pieces: the arena's run and the high run apart.
    int pieces = 0;
    CHECK_EQ(guest_window_each_piece(view, 0, 2 * CHUNK, count_piece, &pieces), 0);
    CHECK_EQ(pieces, 1);
    // Past the guest's addresses: no slot.
    CHECK(guest_window_give_slots(&window, UINT64_C(1) << 47, CHUNK) != 0);
    CHECK(guest_window_give_slots(&window, high, UINT64_MAX) != 0);

    // Closed, the window is kept, as a new one is: the high run's slots given back (their entries none
    // again, on the pages that were made: no other is made), the arena's where they were.
    uintptr_t delta_table = (uintptr_t)view->delta;
    size_t made_before_close = pages_made;
    released_bytes = 0;
    guest_window_close(&window);
    CHECK_EQ(guest_window_kept(), 1);
    CHECK(!guest_window_active(&window.view));
    CHECK_EQ(pages_made, made_before_close);
    // The high runs: a group of four and the chunk after it, then the rest of the next group and the one after.
    CHECK_EQ(released_bytes, 9 * CHUNK);
    // Another kind of window takes none of it.
    GuestWindowTables other;
    CHECK_EQ(guest_window_chunked_init(&other, &host, SHIFT + 1, arena), 0);
    CHECK((uintptr_t)other.view.delta != delta_table);
    CHECK_EQ(guest_window_kept(), 1);
    guest_window_destroy(&other);
    // The same kind takes it again.
    window = (GuestWindowTables){0};
    CHECK_EQ(guest_window_chunked_init(&window, &host, SHIFT, arena), 0);
    CHECK_EQ(guest_window_kept(), 0);
    CHECK_EQ((uintptr_t)view->delta, delta_table);
    CHECK_EQ(guest_window_host(view, 0), at_zero);
    CHECK_EQ(guest_window_host(view, 3 * CHUNK + 5), at_zero + 3 * CHUNK + 5);
    CHECK((uint64_t)guest_window_host(view, high) >> 47);
    CHECK((uint64_t)guest_window_host(view, high + 6 * CHUNK) >> 47);
    CHECK(!guest_window_holds(view, run));
    CHECK_EQ(guest_window_entry(view, view->reverse, run >> SHIFT), GUEST_WINDOW_NO_CHUNK);
    // ... and gives slots as a new one does.
    CHECK_EQ(guest_window_give_slots(&window, high + CHUNK, CHUNK), 0);
    CHECK_EQ(guest_window_guest(view, guest_window_host(view, high + CHUNK + 7)), high + CHUNK + 7);
    // At most GUEST_WINDOW_KEPT are kept; the rest are given back.
    GuestWindowTables many[GUEST_WINDOW_KEPT + 1];
    for (int i = 0; i <= GUEST_WINDOW_KEPT; ++i) CHECK_EQ(guest_window_linear(&many[i], &host, GUEST_WINDOW_ALIGN), 0);
    for (int i = 0; i <= GUEST_WINDOW_KEPT; ++i) guest_window_close(&many[i]);
    CHECK_EQ(guest_window_kept(), GUEST_WINDOW_KEPT);
    CHECK_EQ(guest_window_linear(&many[0], &host, GUEST_WINDOW_ALIGN), 0);
    CHECK_EQ(guest_window_kept(), GUEST_WINDOW_KEPT - 1);
    guest_window_destroy(&many[0]);
    guest_window_drop_kept();
    CHECK_EQ(guest_window_kept(), 0);
    guest_window_destroy(&window);
    return check_result();
}
