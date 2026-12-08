// The tables of a paged guest window (guest_paged.h).

#include "guest_paged.h"
#include "core/linux_errno.h"

#include <assert.h>
#include <string.h>

enum {
    PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT,
    RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE,
    ACCESS = GUEST_WINDOW_PAGE_MAPPED | RW, // a page's bits but COPY
};

static uint64_t chunk_bytes(const GuestPaged *window) { return UINT64_C(1) << window->view.shift; }
static uint64_t pages_per_chunk(const GuestPaged *window) {
    return UINT64_C(1) << (window->view.shift - GUEST_WINDOW_PAGE_SHIFT);
}

size_t guest_paged_table_bytes(unsigned shift, uint64_t size) {
    uint64_t chunks = size >> shift, pages = size >> GUEST_WINDOW_PAGE_SHIFT;
    return (size_t)(3 * chunks * sizeof(uintptr_t) + pages);
}

void guest_paged_init(GuestPaged *window, const GuestPagedHost *host, unsigned shift, uint64_t size, void *tables) {
    assert(shift >= GUEST_WINDOW_PAGE_SHIFT && shift - GUEST_WINDOW_PAGE_SHIFT <= 5);
    uint64_t chunks = size >> shift;
    uintptr_t *slot = tables, *load = slot + chunks, *store = load + chunks;
    uint8_t *pages = (uint8_t *)(store + chunks);
    *window = (GuestPaged){
        .view = {.size = size, .shift = shift, .slot = slot, .load = load, .store = store, .pages = pages},
        .host = host, .slot = slot, .load = load, .store = store, .pages = pages, .chunks = chunks,
    };
}

// Whether chunk `chunk` (one the window has) is not the window's alone.
static int shared(const GuestPaged *window, uintptr_t chunk) {
    return chunk == window->host->zero || window->host->shared(window->host->context, chunk);
}

static void let_go(const GuestPaged *window, uintptr_t chunk) {
    if (chunk != window->host->zero) window->host->give(window->host->context, chunk);
}

// The entries of chunk `chunk` and its pages' COPY bits, from its pages: the translated code's
// entries are its slot where all of them allow the access (and, for the store entry, the chunk is the
// window's alone), else 0. A chunk with no page mapped goes back to the host. The pages the guest may
// write of a chunk of the window's own the host hears of (GuestPagedHost.dirty).
static void settle(GuestPaged *window, uint64_t chunk) {
    uint64_t count = pages_per_chunk(window);
    uint8_t *page = &window->pages[chunk * count];
    unsigned all = ACCESS, any = 0;
    for (uint64_t i = 0; i < count; ++i) all &= page[i], any |= page[i];
    uintptr_t slot = window->slot[chunk];
    if (!any && slot) {
        let_go(window, slot);
        window->slot[chunk] = slot = 0;
    }
    int copy = slot && shared(window, slot);
    for (uint64_t i = 0; i < count; ++i)
        if (page[i]) page[i] = (uint8_t)((page[i] & ACCESS) | (copy ? GUEST_WINDOW_PAGE_COPY : 0));
    for (uint64_t i = 0; slot && !copy && i < count; ++i) { // runs of writable pages
        if (!(page[i] & GUEST_WINDOW_PAGE_WRITE)) continue;
        uint64_t run = i + 1;
        while (run < count && (page[run] & GUEST_WINDOW_PAGE_WRITE)) ++run;
        window->host->dirty(window->host->context, slot + (uintptr_t)(i * PAGE), (size_t)((run - i) * PAGE));
        i = run;
    }
    window->load[chunk] = all & GUEST_WINDOW_PAGE_READ ? slot : 0;
    window->store[chunk] = (all & RW) == RW && !copy ? slot : 0;
}

// Makes chunk `chunk` (which has a slot) the window's alone. 0 or -ENOMEM.
static int own(GuestPaged *window, uint64_t chunk) {
    uintptr_t slot = window->slot[chunk];
    if (!shared(window, slot)) { // the last one to hold it: the window's again, as it is
        settle(window, chunk);
        return 0;
    }
    uintptr_t copy = window->host->copy(window->host->context, slot);
    if (!copy) return -LINUX_ENOMEM;
    let_go(window, slot);
    window->slot[chunk] = copy;
    settle(window, chunk);
    return 0;
}

// Whether chunk `chunk` is to be made the window's own before it is written: its pages say it is not
// (GUEST_WINDOW_PAGE_COPY), which holds also once the others that held it let go of it, until it is
// settled again (own).
static int needs_own(const GuestPaged *window, uint64_t chunk) {
    if (!window->slot[chunk] || window->store[chunk]) return 0;
    uint64_t per = pages_per_chunk(window);
    unsigned bits = 0;
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page) bits |= window->pages[page];
    return (bits & GUEST_WINDOW_PAGE_COPY) != 0;
}

uint64_t guest_paged_own(GuestPaged *window, uint64_t start, uint64_t size) {
    uint64_t shift = window->view.shift;
    for (uint64_t chunk = start >> shift; size && chunk <= (start + size - 1) >> shift; ++chunk)
        if (needs_own(window, chunk) && own(window, chunk)) {
            uint64_t owned = (chunk << shift) - start;
            return chunk << shift > start ? owned : 0;
        }
    return size;
}

// The first two steps of making [start, start + size) (whole pages, mapped) read as zeroes: a chunk
// it covers in part (only the first and the last can be) is made the window's own, so that a chunk
// that cannot be copied fails it before anything changes (0 or -ENOMEM); then a chunk it covers whole
// is the host's chunk of zeroes, and one it covers in part is cleared there.
static int own_ends(GuestPaged *window, uint64_t start, uint64_t size) {
    uint64_t shift = window->view.shift, end = start + size, first = start >> shift, last = (end - 1) >> shift;
    for (uint64_t chunk = first; size && chunk <= last; chunk += last > first ? last - first : 1) {
        uint64_t low = chunk << shift;
        int whole = start <= low && end >= low + chunk_bytes(window);
        uintptr_t slot = window->slot[chunk];
        if (!whole && slot && slot != window->host->zero && needs_own(window, chunk) && own(window, chunk))
            return -LINUX_ENOMEM;
    }
    return 0;
}

static void zero_contents(GuestPaged *window, uint64_t start, uint64_t size) {
    uint64_t shift = window->view.shift, bytes = chunk_bytes(window), end = start + size;
    for (uint64_t chunk = start >> shift; size && chunk <= (end - 1) >> shift; ++chunk) {
        uint64_t low = chunk << shift, high = low + bytes;
        uint64_t from = start > low ? start : low, to = end < high ? end : high;
        uintptr_t slot = window->slot[chunk];
        if (slot != window->host->zero) {
            if (!slot || (from == low && to == high)) { // the chunk of zeroes
                if (slot) let_go(window, slot);
                window->slot[chunk] = window->host->zero;
            } else {
                window->host->clear(window->host->context, slot + (uintptr_t)(from - low), (size_t)(to - from));
            }
        }
        settle(window, chunk);
    }
}

static int zero_range(GuestPaged *window, uint64_t start, uint64_t size) {
    int error = own_ends(window, start, size);
    if (!error) zero_contents(window, start, size);
    return error;
}

// Sets the pages of [start, start + size) to `bits`: all of them, or (not `all`) the mapped ones;
// chunk by chunk, each settled after. A chunk without a slot has no page mapped.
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
    return GUEST_WINDOW_PAGE_MAPPED | (access & RW);
}

int guest_paged_map(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    int error = own_ends(window, start, size);
    if (error) return error;
    memset(&window->pages[start / PAGE], (int)page_bits(access), (size_t)(size / PAGE));
    zero_contents(window, start, size); // which settles each chunk
    return 0;
}

void guest_paged_protect(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    set_pages(window, start, size, 0, page_bits(access));
}

void guest_paged_unmap(GuestPaged *window, uint64_t start, uint64_t size) {
    set_pages(window, start, size, 1, 0);
}

int guest_paged_zero(GuestPaged *window, uint64_t start, uint64_t size) {
    // Only mapped pages: a run of them at a time, so that pages not mapped stay without a chunk.
    uint64_t end = start + size;
    while (start < end) {
        while (start < end && !window->pages[start / PAGE]) start += PAGE;
        uint64_t run = start;
        while (run < end && window->pages[run / PAGE]) run += PAGE;
        if (run > start) {
            int error = zero_range(window, start, run - start);
            if (error) return error;
        }
        start = run;
    }
    return 0;
}

// Whether `window` has a page mapped in chunk `chunk` outside [low, high).
static int mapped_outside(const GuestPaged *window, uint64_t chunk, uint64_t low, uint64_t high) {
    uint64_t per = pages_per_chunk(window);
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page)
        if (window->pages[page] && (page * PAGE < low || page * PAGE >= high)) return 1;
    return 0;
}

int guest_paged_fork(GuestPaged *child, GuestPaged *parent, uint64_t start, uint64_t size) {
    uint64_t shift = child->view.shift, bytes = chunk_bytes(child), end = start + size;
    for (uint64_t chunk = start >> shift; size && chunk <= (end - 1) >> shift; ++chunk) {
        uint64_t low = chunk << shift, from = start > low ? start : low, to = end < low + bytes ? end : low + bytes;
        uintptr_t theirs = parent->slot[chunk], ours = child->slot[chunk];
        if (theirs == ours || !theirs) continue; // the same chunk already, or nothing to copy
        if (theirs == parent->host->zero) { // zeroes
            int error = zero_range(child, from, to - from);
            if (error) return error;
        } else if ((!ours || ours == child->host->zero) && !mapped_outside(child, chunk, from, to)) {
            // Shared: what the child has of the chunk is all the parent's.
            parent->host->hold(parent->host->context, theirs);
            child->slot[chunk] = theirs;
            settle(child, chunk);
            settle(parent, chunk);
        } else { // the child has other memory in the chunk: a copy of the part
            if (own(child, chunk)) return -LINUX_ENOMEM;
            uintptr_t at = child->slot[chunk] + (uintptr_t)(from - low);
            memcpy((void *)at, (const void *)(theirs + (uintptr_t)(from - low)), (size_t)(to - from));
            child->host->dirty(child->host->context, at, (size_t)(to - from));
        }
    }
    return 0;
}

void guest_paged_clear(GuestPaged *window) {
    for (uint64_t chunk = 0; chunk < window->chunks; ++chunk)
        if (window->slot[chunk]) guest_paged_unmap(window, chunk << window->view.shift, chunk_bytes(window));
}
