// The tables of a paged guest window (guest_paged.h).

#include "guest_paged.h"
#include "core/linux_errno.h"

#include <string.h>

enum { PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT, RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE };

static uint64_t pages_per_chunk(const GuestPaged *window) {
    return UINT64_C(1) << (window->view.shift - GUEST_WINDOW_PAGE_SHIFT);
}

size_t guest_paged_table_bytes(unsigned shift, uint64_t size) {
    uint64_t chunks = size >> shift, pages = size >> GUEST_WINDOW_PAGE_SHIFT;
    return (size_t)(3 * chunks * sizeof(uintptr_t) + pages);
}

void guest_paged_init(GuestPaged *window, const GuestPagedHost *host, unsigned shift, uint64_t size, void *tables) {
    uint64_t chunks = size >> shift;
    uintptr_t *slot = tables, *load = slot + chunks, *store = load + chunks;
    uint8_t *pages = (uint8_t *)(store + chunks);
    *window = (GuestPaged){
        .view = {.size = size, .shift = shift, .slot = slot, .load = load, .store = store, .pages = pages},
        .host = host, .slot = slot, .load = load, .store = store, .pages = pages, .chunks = chunks,
    };
}

// The translated code's entries of chunk `chunk`, from its pages: its slot where all of them allow
// the access, else 0. A chunk with no page mapped gives its slot back.
static void settle(GuestPaged *window, uint64_t chunk) {
    uint64_t count = pages_per_chunk(window);
    const uint8_t *page = &window->pages[chunk * count];
    unsigned all = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE, any = 0;
    for (uint64_t i = 0; i < count; ++i) all &= page[i], any |= page[i];
    uintptr_t slot = window->slot[chunk];
    if (!any && slot) {
        window->host->give(window->host->context, slot);
        window->slot[chunk] = slot = 0;
    }
    window->load[chunk] = all & GUEST_WINDOW_PAGE_READ ? slot : 0;
    window->store[chunk] = (all & RW) == RW ? slot : 0;
}

// Sets the pages of [start, start + size) to `bits`: all of them, or (not `all`) the mapped ones;
// chunk by chunk, each settled after. A chunk without a slot has no page mapped: mapping gave every
// chunk of its range one first, and there is nothing else to change there.
static void set_pages(GuestPaged *window, uint64_t start, uint64_t size, int all, unsigned bits) {
    uint64_t first = start / PAGE, end = (start + size) / PAGE, per = pages_per_chunk(window);
    while (first < end) {
        uint64_t chunk = first / per, stop = (chunk + 1) * per < end ? (chunk + 1) * per : end;
        if (window->slot[chunk]) {
            for (uint64_t page = first; page < stop; ++page)
                if (all || window->pages[page]) window->pages[page] = (uint8_t)bits;
            settle(window, chunk);
        }
        first = stop;
    }
}

static unsigned page_bits(unsigned access) {
    return GUEST_WINDOW_PAGE_MAPPED | (access & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE));
}

int guest_paged_map(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    uint64_t shift = window->view.shift;
    for (uint64_t chunk = start >> shift; size && chunk <= (start + size - 1) >> shift; ++chunk) {
        if (window->slot[chunk]) continue;
        uintptr_t slot = window->host->take(window->host->context);
        if (!slot) { // the slots taken for the range go back, where nothing else of their chunk is mapped
            for (uint64_t back = start >> shift; back < chunk; ++back) settle(window, back);
            return -LINUX_ENOMEM;
        }
        window->slot[chunk] = slot;
    }
    set_pages(window, start, size, 1, page_bits(access));
    return 0;
}

void guest_paged_protect(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    set_pages(window, start, size, 0, page_bits(access));
}

void guest_paged_unmap(GuestPaged *window, uint64_t start, uint64_t size) {
    set_pages(window, start, size, 1, 0);
}

void guest_paged_clear(GuestPaged *window) {
    for (uint64_t chunk = 0; chunk < window->chunks; ++chunk)
        if (window->slot[chunk]) guest_paged_unmap(window, chunk << window->view.shift, UINT64_C(1) << window->view.shift);
}
