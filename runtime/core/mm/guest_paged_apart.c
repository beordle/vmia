// Pages apart (guest_paged_apart.h).

#include "guest_paged_apart.h"
#include "core/linux_errno.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t page; // its number
    uintptr_t at;  // the host address of its bytes
} Apart;

struct GuestPagedApart {
    size_t count, capacity;
    Apart entry[]; // in order of `page`
};

enum {
    PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT,
    APART = GUEST_WINDOW_PAGE_APART,
    SHARED = GUEST_PAGED_SHARED,
    BITS = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE | SHARED,
};

static uintptr_t chunk_of(const GuestPaged *window, uintptr_t at) {
    return at & ~(uintptr_t)((UINT64_C(1) << window->view.shift) - 1);
}

// The index of the first page apart numbered `page` or more.
static size_t find(const GuestPagedApart *apart, uint64_t page) {
    size_t low = 0, high = apart ? apart->count : 0;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (apart->entry[middle].page < page) low = middle + 1;
        else high = middle;
    }
    return low;
}

int guest_paged_apart_reserve(GuestPaged *window, size_t more) {
    GuestPagedApart *apart = window->apart;
    size_t count = apart ? apart->count : 0, capacity = apart ? apart->capacity : 0;
    if (more <= capacity - count) return 0;
    size_t want = capacity ? capacity : 16;
    while (want - count < more) want *= 2;
    GuestPagedApart *grown = realloc(apart, sizeof(*grown) + want * sizeof(Apart));
    if (!grown) return -LINUX_ENOMEM;
    if (!apart) grown->count = 0;
    grown->capacity = want;
    window->apart = grown;
    return 0;
}

void guest_paged_apart_set(GuestPaged *window, uint64_t page, uintptr_t at, unsigned bits) {
    GuestPagedApart *apart = window->apart;
    size_t i = find(apart, page);
    window->host->hold(window->host->context, chunk_of(window, at));
    if (i < apart->count && apart->entry[i].page == page) {
        window->host->give(window->host->context, chunk_of(window, apart->entry[i].at));
        apart->entry[i].at = at;
    } else {
        assert(apart->count < apart->capacity); // reserved
        memmove(&apart->entry[i + 1], &apart->entry[i], (apart->count - i) * sizeof(Apart));
        apart->entry[i] = (Apart){page, at};
        ++apart->count;
    }
    window->pages[page] = (uint8_t)((bits & BITS) | APART);
}

void guest_paged_apart_drop(GuestPaged *window, uint64_t first, uint64_t end) {
    GuestPagedApart *apart = window->apart;
    size_t from = find(apart, first), to = from;
    for (; apart && to < apart->count && apart->entry[to].page < end; ++to) {
        window->host->give(window->host->context, chunk_of(window, apart->entry[to].at));
        window->pages[apart->entry[to].page] = 0;
    }
    if (to == from) return;
    memmove(&apart->entry[from], &apart->entry[to], (apart->count - to) * sizeof(Apart));
    apart->count -= to - from;
    if (!apart->count) { // none: the window holds no memory of its own for them
        free(apart);
        window->apart = NULL;
    }
}

uintptr_t guest_paged_apart_bytes(const GuestPaged *window, uint64_t page) {
    if (window->pages[page] & APART) {
        size_t i = find(window->apart, page);
        assert(i < window->apart->count && window->apart->entry[i].page == page);
        return window->apart->entry[i].at;
    }
    uint64_t shift = window->view.shift - GUEST_WINDOW_PAGE_SHIFT;
    uintptr_t slot = window->slot[page >> shift];
    return slot ? slot + (uintptr_t)((page & ((UINT64_C(1) << shift) - 1)) * PAGE) : 0;
}

uintptr_t guest_paged_apart_view(const GuestWindow *view, uint64_t page) {
    return guest_paged_apart_bytes((const GuestPaged *)view, page); // the view is a GuestPaged's first
}

int guest_paged_apart_new(GuestPaged *window, uint64_t start, uint64_t size, unsigned bits) {
    uint64_t first = start / PAGE, count = size / PAGE, mask = (UINT64_C(1) << window->view.shift) - 1;
    if (guest_paged_apart_reserve(window, (size_t)count)) return -LINUX_ENOMEM;
    uintptr_t chunk = window->host->copy(window->host->context, window->host->zero);
    if (!chunk) return -LINUX_ENOMEM;
    for (uint64_t i = 0; i < count; ++i)
        guest_paged_apart_set(window, first + i, chunk + (uintptr_t)(((first + i) * PAGE) & mask), bits | SHARED);
    window->host->give(window->host->context, chunk); // the pages hold it
    return 0;
}

int guest_paged_apart_out(GuestPaged *window, uint64_t chunk, uint64_t low, uint64_t high) {
    uint64_t per = UINT64_C(1) << (window->view.shift - GUEST_WINDOW_PAGE_SHIFT), count = 0;
    uintptr_t slot = window->slot[chunk];
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page)
        if ((window->pages[page] & (SHARED | APART)) == SHARED && (page * PAGE < low || page * PAGE >= high)) ++count;
    if (guest_paged_apart_reserve(window, (size_t)count)) return -LINUX_ENOMEM;
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page)
        if ((window->pages[page] & (SHARED | APART)) == SHARED && (page * PAGE < low || page * PAGE >= high))
            guest_paged_apart_set(window, page, slot + (uintptr_t)((page - chunk * per) * PAGE), window->pages[page]);
    // What the slot held besides is the caller's to replace: the slot is the chunk of zeroes now.
    if (slot && slot != window->host->zero) window->host->give(window->host->context, slot);
    window->slot[chunk] = window->host->zero;
    return 0;
}

int guest_paged_apart_take(GuestPaged *window, uint64_t to, const GuestPaged *source, uint64_t from,
                           uint64_t size, unsigned bits) {
    uint64_t count = size / PAGE, target = to / PAGE, origin = from / PAGE;
    for (uint64_t i = 0; i < count; ++i)
        if (!(source->pages[origin + i] & SHARED) || !guest_paged_apart_bytes(source, origin + i))
            return -LINUX_EFAULT;
    if (guest_paged_apart_reserve(window, (size_t)count)) return -LINUX_ENOMEM;
    for (uint64_t i = 0; i < count; ++i) {
        unsigned page_bits = bits ? bits : source->pages[origin + i];
        guest_paged_apart_set(window, target + i, guest_paged_apart_bytes(source, origin + i),
                              page_bits | SHARED | GUEST_WINDOW_PAGE_MAPPED);
    }
    return 0;
}
