#include "pager.h"

#include <errno.h>
#include <stdlib.h>

enum { ACCESS = 7, MISSING = 8, PRESENT = 16, RETIRED = 32 };

int guest_pager_init(GuestPager *p, uint64_t base, uint64_t size, size_t page,
                     int (*publish)(uint64_t, size_t, unsigned)) {
    if (!page || !size || page & (page - 1) || (base | size) & (page - 1) ||
        size > UINT64_MAX - base || size / page > SIZE_MAX || !publish) return -EINVAL;
    unsigned char *pages = calloc((size_t)(size / page), 1);
    if (!pages) return -ENOMEM;
    *p = (GuestPager){.base = base, .size = size, .page_size = page, .pages = pages, .publish = publish};
    return 0;
}

void guest_pager_destroy(GuestPager *p) {
    free(p->pages);
    *p = (GuestPager){0};
}

int guest_pager_track(GuestPager *p, uint64_t start, size_t size, unsigned permissions) {
    if (!p->pages || start < p->base || start - p->base >= p->size || !size ||
        size > p->size - (start - p->base) || (start | size) & (p->page_size - 1) ||
        permissions & ~ACCESS) return -EINVAL;
    size_t first = (size_t)((start - p->base) / p->page_size), count = size / p->page_size;
    for (size_t i = first; i < first + count; ++i)
        if (p->pages[i] & (MISSING | PRESENT)) return -EINVAL;
    for (size_t i = first; i < first + count; ++i) p->pages[i] = MISSING | permissions;
    p->missing += count;
    return 0;
}

static int span(const GuestPager *p, uint64_t start, size_t size, size_t *first, size_t *end) {
    if (!p->pages || !size || start >= p->base + p->size) return 0;
    if (start < p->base) {
        if (p->base - start >= size) return 0;
        size -= (size_t)(p->base - start);
        start = p->base;
    }
    uint64_t from = start - p->base;
    if (size > p->size - from) size = (size_t)(p->size - from);
    *first = (size_t)(from / p->page_size);
    *end = (size_t)((from + size - 1) / p->page_size) + 1;
    return 1;
}

void guest_pager_forget(GuestPager *p, uint64_t start, size_t size) {
    size_t first, end;
    if (!span(p, start, size, &first, &end)) return;
    for (size_t i = first; i < end; ++i) {
        if (p->pages[i] & MISSING) --p->missing;
        if (p->pages[i]) p->pages[i] = RETIRED;
    }
}

static int publish(GuestPager *p, size_t first, size_t end) {
    unsigned access = p->pages[first] & ACCESS;
    int error = p->publish(p->base + first * p->page_size, (end - first) * p->page_size, access);
    if (error) return error;
    for (size_t i = first; i < end; ++i) p->pages[i] = PRESENT | access;
    p->missing -= end - first;
    return 0;
}

int guest_pager_prepare(GuestPager *p, uint64_t start, size_t size) {
    size_t first, end;
    if (!p->missing || !span(p, start, size, &first, &end)) return 0;
    for (size_t i = first; i < end;) {
        unsigned state = p->pages[i];
        if (!(state & MISSING)) { ++i; continue; }
        size_t next = i + 1;
        while (next < end && p->pages[next] == state) ++next;
        int error = publish(p, i, next);
        if (error) return error;
        i = next;
    }
    return 0;
}

int guest_pager_fault(GuestPager *p, uint64_t address, unsigned required, int allow_retry) {
    size_t slot, end;
    if (!span(p, address, 1, &slot, &end)) return 0;
    unsigned state = p->pages[slot];
    // An exception raised before MAP_FIXED or munmap can arrive after the
    // change. Retry the host access once without publishing the old page.
    if (state == RETIRED) return allow_retry;
    if (!(state & ACCESS) || (state & required) != required) return 0;
    if (!(state & MISSING)) return (state & PRESENT) && allow_retry;
    int error = publish(p, slot, slot + 1);
    return error ? error : 1;
}
