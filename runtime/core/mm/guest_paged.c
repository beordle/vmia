// The tables of a paged guest window (guest_paged.h).

#include "guest_paged.h"
#include "guest_paged_apart.h"
#include "core/linux_errno.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT,
    RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE,
    ACCESS = GUEST_WINDOW_PAGE_MAPPED | RW, // what a page allows
    SHARED = GUEST_PAGED_SHARED,            // a page of shared memory: this file's, readers never see it
    APART = GUEST_WINDOW_PAGE_APART,        // a page whose bytes are not in its chunk's slot (guest_paged_apart.h)
    LAZY = GUEST_WINDOW_PAGE_LAZY,          // software PROT_NONE: page awaits lazy snapshot fill
    KEEP = ACCESS | SHARED | APART | LAZY,  // a page's bits but COPY, which settle works out
};
_Static_assert((GUEST_PAGED_SHARED & (ACCESS | GUEST_WINDOW_PAGE_COPY | APART | LAZY)) == 0, "a bit of its own");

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
        .view = {.size = size, .shift = shift, .slot = slot, .load = load, .store = store, .pages = pages,
                 .apart = guest_paged_apart_view},
        .host = host, .slot = slot, .load = load, .store = store, .pages = pages, .chunks = chunks,
    };
    kernel_mutex_init(&window->own_lock);
}

void guest_paged_destroy(GuestPaged *window) { kernel_mutex_destroy(&window->own_lock); }

// Whether chunk `chunk` (one the window has) is not the window's alone: the chunk of zeroes, bytes the
// host lent, or a chunk another window holds too.
static int shared(const GuestPaged *window, uintptr_t chunk) {
    return chunk == window->host->zero || window->host->shared(window->host->context, chunk);
}

static void let_go(const GuestPaged *window, uintptr_t chunk) {
    if (chunk != window->host->zero) window->host->give(window->host->context, chunk);
}

// The bits of the mapped pages of chunk `chunk` outside [low, high) whose bytes are in its slot (not
// apart): 0 where it has none. With GUEST_PAGED_SHARED, the slot is shared memory (never both).
static unsigned in_slot(const GuestPaged *window, uint64_t chunk, uint64_t low, uint64_t high) {
    uint64_t per = pages_per_chunk(window);
    unsigned bits = 0;
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page)
        if (!(window->pages[page] & APART) && (page * PAGE < low || page * PAGE >= high)) bits |= window->pages[page];
    return bits;
}

// The entries of chunk `chunk` and its pages' COPY bits, from its pages: the translated code's
// entries are its slot where all of them allow the access (and, for the store entry, the chunk is
// written in place: the window's alone, or shared memory) and none is apart, else 0. A chunk with no
// page mapped goes back to the host; one whose mapped pages are all apart has the chunk of zeroes. The
// pages the guest may write of a chunk written in place the host hears of (GuestPagedHost.dirty).
// Shared memory is never the chunk of zeroes (guest_paged_map).
static void settle(GuestPaged *window, uint64_t chunk) {
    uint64_t count = pages_per_chunk(window);
    uint8_t *page = &window->pages[chunk * count];
    unsigned all = ACCESS, any = 0, held = in_slot(window, chunk, 0, 0);
    for (uint64_t i = 0; i < count; ++i) all &= page[i], any |= page[i];
    uintptr_t slot = window->slot[chunk];
    if (!(held & GUEST_WINDOW_PAGE_MAPPED) && slot != (any ? window->host->zero : 0)) {
        if (slot) let_go(window, slot);
        window->slot[chunk] = slot = any ? window->host->zero : 0;
    }
    // Every slot given is settled after. (guest_paged_own, which other threads may run beside a reader
    // of `used`, only settles chunks that had one.)
    if (slot && chunk >= window->used) window->used = chunk + 1;
    int copy = slot && (slot == window->host->zero || (!(held & SHARED) && shared(window, slot)));
    for (uint64_t i = 0; slot && !copy && i < count; ++i) { // runs of writable pages in the slot
        if ((page[i] & (GUEST_WINDOW_PAGE_WRITE | APART)) != GUEST_WINDOW_PAGE_WRITE) continue;
        uint64_t run = i + 1;
        while (run < count && (page[run] & (GUEST_WINDOW_PAGE_WRITE | APART)) == GUEST_WINDOW_PAGE_WRITE) ++run;
        window->host->dirty(window->host->context, slot + (uintptr_t)(i * PAGE), (size_t)((run - i) * PAGE));
        i = run;
    }
    // Another window may have come to hold it (dedup_ro) until the host heard that it is written.
    if (slot && !copy && !(held & SHARED)) copy = shared(window, slot);
    for (uint64_t i = 0; i < count; ++i)
        if (page[i]) page[i] = (uint8_t)((page[i] & KEEP) | (copy && !(page[i] & APART) ? GUEST_WINDOW_PAGE_COPY : 0));
    for (uint64_t i = 0; (any & APART) && i < count; ++i) // writable pages apart: shared memory, written in place
        if ((page[i] & (GUEST_WINDOW_PAGE_WRITE | APART)) == (GUEST_WINDOW_PAGE_WRITE | APART))
            window->host->dirty(window->host->context, guest_paged_apart_bytes(window, chunk * count + i), PAGE);
    int direct = !(any & (APART | LAZY));
    window->load[chunk] = direct && all & GUEST_WINDOW_PAGE_READ ? slot : 0; // `all` has no SHARED of its own
    window->store[chunk] = direct && (all & RW) == RW && !copy ? slot : 0;
}

// Makes chunk `chunk` (which has a slot) the window's alone. 0 or -ENOMEM. `root` is the window whose
// `moves` says so: `window`, or the one it is a band of. Other threads may read and write the window
// meanwhile, so the count goes up when the tables give the new chunk and before anybody may write it:
// who sees what was written there sees also that the old chunk is not it any more.
static int own(GuestPaged *window, uint64_t chunk, GuestPaged *root) {
    uintptr_t slot = window->slot[chunk];
    if (!shared(window, slot)) { // the last one to hold it: the window's again, as it is
        window->host->dirty(window->host->context, slot, 0); // it is to be written
        settle(window, chunk);
        if (!shared(window, slot)) return 0;
    }
    uintptr_t copy = window->host->copy(window->host->context, slot);
    if (!copy) return -LINUX_ENOMEM;
    window->slot[chunk] = copy;
    if (window->load[chunk]) window->load[chunk] = copy;
    atomic_fetch_add_explicit(&root->moves, 1, memory_order_acq_rel);
    // Whoever holds the old one alone may write it in place: not before this window's other threads,
    // which may have read the tables just before, are done with it.
    if (slot != window->host->zero && window->host->leave) window->host->leave(window->host->context, slot);
    else let_go(window, slot);
    settle(window, chunk);
    return 0;
}

// Whether chunk `chunk` is to be made the window's own before it is written: its pages say it is not
// (GUEST_WINDOW_PAGE_COPY), which holds also once the others that held it let go of it, until it is
// settled again (own); or another window came to hold it since it was settled (dedup_ro).
static int needs_own(const GuestPaged *window, uint64_t chunk) {
    if (!window->slot[chunk] || window->store[chunk]) return 0;
    uint64_t per = pages_per_chunk(window);
    unsigned bits = 0;
    for (uint64_t page = chunk * per; page < (chunk + 1) * per; ++page) bits |= window->pages[page];
    return (bits & GUEST_WINDOW_PAGE_COPY) || (!(bits & SHARED) && shared(window, window->slot[chunk]));
}

static uint64_t own_range(GuestPaged *window, uint64_t start, uint64_t size, GuestPaged *root) {
    if (!size) return 0;
    if (start >= window->view.size) {
        if (!window->high_paged) return 0;
        uint64_t done = 0;
        while (done < size) {
            uint64_t base = 0;
            GuestPaged *sub = window->high_paged(window, start + done, &base);
            if (!sub) break;
            uint64_t in_band = base + sub->view.size - (start + done);
            uint64_t piece = size - done < in_band ? size - done : in_band;
            uint64_t owned = own_range(sub, start + done - base, piece, root);
            done += owned;
            if (owned < piece) break;
        }
        return done;
    }
    uint64_t shift = window->view.shift, owned = size;
    kernel_mutex_lock(&window->own_lock); // what another thread makes its own meanwhile is looked at after
    for (uint64_t chunk = start >> shift; size && chunk <= (start + size - 1) >> shift; ++chunk)
        if (needs_own(window, chunk) && own(window, chunk, root)) {
            owned = chunk << shift > start ? (chunk << shift) - start : 0;
            break;
        }
    kernel_mutex_unlock(&window->own_lock);
    return owned;
}

uint64_t guest_paged_own(GuestPaged *window, uint64_t start, uint64_t size) {
    return own_range(window, start, size, window);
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
        if (!whole && slot && slot != window->host->zero && needs_own(window, chunk) && own(window, chunk, window))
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
    if (all) guest_paged_apart_drop(window, first, end); // what was apart there is not
    if (end > window->used * per) end = window->used * per;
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
    return GUEST_WINDOW_PAGE_MAPPED | (access & (RW | SHARED));
}

// What mapping [from, to) (part of chunk `chunk`) with `access` needs first, so that the chunk's slot
// never holds both shared memory and other memory (guest_paged.h): 1 where the new pages are to be
// apart (shared memory where the slot has other memory, or shared memory others hold), else 0, with
// the slot's shared memory apart where other memory comes into the slot (0 or -ENOMEM).
static int make_room(GuestPaged *window, uint64_t chunk, uint64_t from, uint64_t to, unsigned access) {
    uintptr_t slot = window->slot[chunk];
    unsigned held = in_slot(window, chunk, 0, 0), other = in_slot(window, chunk, from, to);
    int others = slot && slot != window->host->zero && shared(window, slot);
    if (access & SHARED) {
        if ((other & GUEST_WINDOW_PAGE_MAPPED) && (!(other & SHARED) || others)) return 1;
        if ((held & SHARED) && others) return guest_paged_apart_out(window, chunk, from, to); // none outside
        return 0;
    }
    return held & SHARED ? guest_paged_apart_out(window, chunk, from, to) : 0;
}

int guest_paged_map(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    uint64_t shift = window->view.shift, bytes = chunk_bytes(window), end = start + size;
    guest_paged_apart_drop(window, start / PAGE, end / PAGE); // what is mapped over
    // The chunks at either end that it has in part: apart pieces, which come off the rest.
    uint64_t low = start, high = end, ends[2] = {start >> shift, (end - 1) >> shift};
    int apart[2] = {0, 0}, error = 0;
    for (int e = 0; e < 2 && !error; ++e) {
        uint64_t chunk = ends[e], from = chunk << shift, to = from + bytes;
        if (e && chunk == ends[0]) break;
        if (from < start) from = start;
        if (to > end) to = end;
        if (from == chunk << shift && to == (chunk << shift) + bytes) continue; // all of the chunk
        int room = make_room(window, chunk, from, to, access);
        if (room < 0) error = room;
        else if (room) {
            apart[e] = 1;
            if (!e) low = to;
            else high = from;
        }
    }
    if (!error && high > low) error = own_ends(window, low, high - low);
    if (!error && high > low) {
        memset(&window->pages[low / PAGE], (int)page_bits(access), (size_t)((high - low) / PAGE));
        zero_contents(window, low, high - low); // which settles each chunk
        // Shared memory has its chunks from the start: each window that holds it writes the same chunk.
        if ((access & SHARED) && guest_paged_own(window, low, high - low) != high - low) error = -LINUX_ENOMEM;
    }
    for (int e = 0; e < 2 && !error; ++e) {
        if (!apart[e]) continue;
        uint64_t chunk = ends[e], from = chunk << shift, to = from + bytes;
        if (from < start) from = start;
        if (to > end) to = end;
        if (!window->slot[chunk]) window->slot[chunk] = window->host->zero; // a chunk with a page mapped has a slot
        error = guest_paged_apart_new(window, from, to - from, page_bits(access));
        settle(window, chunk);
    }
    if (error) guest_paged_unmap(window, start, size);
    return error;
}

int guest_paged_map_unmapped(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    uint64_t first = start / PAGE, end = (start + size) / PAGE;
    uint8_t *was = NULL; // which pages it mapped, to unmap again where one run fails
    for (uint64_t page = first; page < end;) {
        if (window->pages[page]) {
            ++page;
            continue;
        }
        uint64_t run = page;
        while (run < end && !window->pages[run]) ++run;
        if (!was) {
            was = calloc((size_t)((end - first + 7) / 8), 1);
            if (!was) return -LINUX_ENOMEM;
        }
        int error = guest_paged_map(window, page * PAGE, (run - page) * PAGE, access);
        if (error) {
            for (uint64_t back = first; back < page;) {
                if (!(was[(back - first) / 8] & (1u << ((back - first) % 8)))) {
                    ++back;
                    continue;
                }
                uint64_t stop = back;
                while (stop < page && (was[(stop - first) / 8] & (1u << ((stop - first) % 8)))) ++stop;
                guest_paged_unmap(window, back * PAGE, (stop - back) * PAGE);
                back = stop;
            }
            free(was);
            return error;
        }
        for (uint64_t i = page; i < run; ++i) was[(i - first) / 8] |= (uint8_t)(1u << ((i - first) % 8));
        page = run;
    }
    free(was);
    return 0;
}

int guest_paged_empty(const GuestPaged *window) {
    if (window->apart) return 0;
    for (uint64_t chunk = 0; chunk < window->used; ++chunk)
        if (window->slot[chunk]) return 0;
    return 1;
}

static void maybe_dedup_ro(GuestPaged *window, uint64_t chunk) {
    if (!window->host->dedup_ro || !window->slot[chunk] || window->slot[chunk] == window->host->zero) return;
    uint64_t per = pages_per_chunk(window);
    unsigned any = 0;
    for (uint64_t p = chunk * per; p < (chunk + 1) * per; ++p) any |= window->pages[p];
    if ((any & GUEST_WINDOW_PAGE_MAPPED) &&
        !(any & (GUEST_WINDOW_PAGE_WRITE | SHARED | APART | LAZY))) {
        uintptr_t cur = window->slot[chunk];
        uintptr_t peer = window->host->dedup_ro(window->host->context, cur);
        if (peer && peer != cur) {
            window->slot[chunk] = peer;
            // Publish `peer` into load[]/store[] before releasing `cur` so concurrent readers
            // never observe `load[chunk] == cur` after `cur` has been released.
            settle(window, chunk);
            let_go(window, cur);
        }
    }
}

void guest_paged_protect(GuestPaged *window, uint64_t start, uint64_t size, unsigned access) {
    uint64_t first = start / PAGE, end = (start + size) / PAGE, per = pages_per_chunk(window);
    int try_dedup = !(access & GUEST_WINDOW_PAGE_WRITE) && window->host->dedup_ro != NULL;
    while (first < end) { // each mapped page keeps whether it is shared memory
        uint64_t chunk = first / per, stop = (chunk + 1) * per < end ? (chunk + 1) * per : end;
        if (window->slot[chunk]) {
            for (uint64_t page = first; page < stop; ++page)
                if (window->pages[page])
                    window->pages[page] = (uint8_t)(page_bits(access) | (window->pages[page] & (SHARED | APART | LAZY)));
            if (try_dedup) maybe_dedup_ro(window, chunk);
            settle(window, chunk);
        }
        first = stop;
    }
}

void guest_paged_set_lazy(GuestPaged *window, uint64_t start, uint64_t size, int lazy) {
    if (!window || !size) return;
    if (start >= window->view.size) {
        if (!window->high_paged) return;
        for (uint64_t done = 0; done < size;) {
            uint64_t base = 0;
            GuestPaged *sub = window->high_paged(window, start + done, &base);
            if (!sub) {
                // Skip to the next page if band is unallocated.
                done += PAGE;
                continue;
            }
            uint64_t in_band = base + sub->view.size - (start + done);
            uint64_t piece = size - done < in_band ? size - done : in_band;
            guest_paged_set_lazy(sub, start + done - base, piece, lazy);
            done += piece;
        }
        return;
    }
    uint64_t first = start / PAGE, end = (start + size + PAGE - 1) / PAGE, per = pages_per_chunk(window);
    uint64_t limit = window->view.size / PAGE;
    if (end > limit) end = limit;
    int try_dedup = !lazy && window->host->dedup_ro != NULL;
    kernel_mutex_lock(&window->own_lock); // the pages' other bits change under it (guest_paged_own)
    while (first < end) {
        uint64_t chunk = first / per, stop = (chunk + 1) * per < end ? (chunk + 1) * per : end;
        if (window->slot[chunk]) {
            for (uint64_t page = first; page < stop; ++page) {
                if (!window->pages[page]) continue;
                // Released: guest_paged_loaded reads it with no lock, and then the page.
                uint8_t bits = (uint8_t)(lazy ? window->pages[page] | LAZY : window->pages[page] & ~LAZY);
                __atomic_store_n(&window->pages[page], bits, __ATOMIC_RELEASE);
            }
            if (try_dedup) maybe_dedup_ro(window, chunk);
            settle(window, chunk);
        }
        first = stop;
    }
    kernel_mutex_unlock(&window->own_lock);
}

int guest_paged_loaded(const GuestPaged *window, uint64_t start, uint64_t size) {
    while (size) {
        const GuestPaged *in = window;
        uint64_t base = 0;
        if (start >= window->view.size) {
            in = window->high_paged ? window->high_paged((GuestPaged *)window, start, &base) : NULL;
            if (!in) return 0;
        }
        uint64_t at = start - base, piece = in->view.size - at < size ? in->view.size - at : size;
        for (uint64_t page = at / PAGE; page <= (at + piece - 1) / PAGE; ++page) {
            unsigned bits = __atomic_load_n(&in->pages[page], __ATOMIC_ACQUIRE);
            if (!bits || bits & LAZY) return 0;
        }
        start += piece, size -= piece;
    }
    return 1;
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

// Whether `window` has a page mapped in chunk `chunk` outside [low, high) in the chunk's slot.
static int mapped_outside(const GuestPaged *window, uint64_t chunk, uint64_t low, uint64_t high) {
    return (in_slot(window, chunk, low, high) & GUEST_WINDOW_PAGE_MAPPED) != 0;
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
            if (own(child, chunk, child)) return -LINUX_ENOMEM;
            uintptr_t at = child->slot[chunk] + (uintptr_t)(from - low);
            memcpy((void *)at, (const void *)(theirs + (uintptr_t)(from - low)), (size_t)(to - from));
            child->host->dirty(child->host->context, at, (size_t)(to - from));
        }
    }
    return 0;
}

// The bits of the pages of [low, high) of `window`.
static unsigned bits_of(const GuestPaged *window, uint64_t low, uint64_t high) {
    unsigned bits = 0;
    for (uint64_t page = low / PAGE; page < high / PAGE; ++page) bits |= window->pages[page];
    return bits;
}

int guest_paged_share(GuestPaged *child, GuestPaged *parent, uint64_t start, uint64_t size, unsigned access) {
    uint64_t shift = child->view.shift, bytes = chunk_bytes(child), end = start + size;
    for (uint64_t chunk = start >> shift; size && chunk <= (end - 1) >> shift; ++chunk) {
        uint64_t low = chunk << shift, from = start > low ? start : low, to = end < low + bytes ? end : low + bytes;
        uintptr_t theirs = parent->slot[chunk], ours = child->slot[chunk];
        guest_paged_apart_drop(child, from / PAGE, to / PAGE);
        // The child has it in the same slot where the parent has it in its slot and the child's slot
        // can be that: else apart, as the parent's bytes are.
        if (!(bits_of(parent, from, to) & APART) && (ours == theirs || !mapped_outside(child, chunk, from, to))) {
            if (!theirs || theirs == parent->host->zero) return -LINUX_EFAULT; // not shared memory there
            memset(&child->pages[from / PAGE], (int)page_bits(access | SHARED), (size_t)((to - from) / PAGE));
            if (ours != theirs) {
                if (ours) let_go(child, ours);
                parent->host->hold(parent->host->context, theirs);
                child->slot[chunk] = theirs;
            }
        } else {
            if (!child->slot[chunk]) child->slot[chunk] = child->host->zero;
            int error = guest_paged_apart_take(child, from, parent, from, to - from, page_bits(access | SHARED));
            if (error) {
                settle(child, chunk);
                return error;
            }
        }
        settle(child, chunk);
    }
    return 0;
}

// Copies [from, from + size) to [to, to + size) of the window (whole pages, a chunk's piece each, mapped), whatever
// they allow: the destination's chunk made the window's own first. 0 or -ENOMEM.
static int copy_piece(GuestPaged *window, uint64_t from, uint64_t to, uint64_t size) {
    uint64_t shift = window->view.shift, mask = chunk_bytes(window) - 1;
    if (guest_paged_own(window, to, size) != size) return -LINUX_ENOMEM;
    uintptr_t source = window->slot[from >> shift], target = window->slot[to >> shift];
    void *at = (void *)(target + (uintptr_t)(to & mask));
    if (source == window->host->zero) memset(at, 0, (size_t)size);
    else memcpy(at, (const void *)(source + (uintptr_t)(from & mask)), (size_t)size);
    window->host->dirty(window->host->context, (uintptr_t)at, (size_t)size); // whole pages
    return 0;
}

// The pages of [start, start + size) of `window` (whole pages of one chunk), whose shared memory went
// elsewhere, are its own memory from now on, as they allowed (what is there the caller replaces).
static void unshare_pages(GuestPaged *window, uint64_t start, uint64_t size) {
    for (uint64_t page = start / PAGE; page < (start + size) / PAGE; ++page) {
        unsigned bits = window->pages[page] & ACCESS;
        if (window->pages[page] & APART) guest_paged_apart_drop(window, page, page + 1);
        window->pages[page] = (uint8_t)bits;
    }
    settle(window, start >> window->view.shift);
}

int guest_paged_move(GuestPaged *window, uint64_t from, uint64_t to, uint64_t size) {
    uint64_t shift = window->view.shift, bytes = chunk_bytes(window), mask = bytes - 1;
    for (uint64_t done = 0; done < size;) {
        uint64_t a = from + done, b = to + done, left = size - done;
        uint64_t piece = bytes - (b & mask) < left ? bytes - (b & mask) : left;
        if (bytes - (a & mask) < piece) piece = bytes - (a & mask);
        uint64_t theirs = a >> shift, ours = b >> shift;
        unsigned bits = bits_of(window, a, a + piece);
        guest_paged_apart_drop(window, b / PAGE, (b + piece) / PAGE); // what was apart where it goes
        int whole = !(bits & APART) && !((a ^ b) & mask) && !mapped_outside(window, theirs, a, a + piece) &&
                    !mapped_outside(window, ours, b, b + piece);
        if (whole) { // the chunk itself, with what its pages are
            memcpy(&window->pages[b / PAGE], &window->pages[a / PAGE], (size_t)(piece / PAGE));
            if (!window->slot[ours]) window->slot[ours] = window->host->zero;
            if (window->slot[ours] != window->host->zero) let_go(window, window->slot[ours]);
            window->slot[ours] = window->slot[theirs];
            window->slot[theirs] = window->host->zero;
            settle(window, ours);
            settle(window, theirs);
        } else if (bits & SHARED) { // shared memory stays where it is: its new place has it apart
            if (!window->slot[ours]) window->slot[ours] = window->host->zero;
            int error = guest_paged_apart_take(window, b, window, a, piece, 0);
            settle(window, ours);
            if (error) return error;
            unshare_pages(window, a, piece);
        } else {
            int error = copy_piece(window, a, b, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

int guest_paged_map_bytes(GuestPaged *window, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes) {
    uint64_t shift = window->view.shift, chunk_size = chunk_bytes(window), mask = chunk_size - 1, end = start + size;
    unsigned bits = page_bits(access | SHARED);
    guest_paged_unmap(window, start, size); // what was there goes: the slots of chunks it had whole too
    for (uint64_t chunk = start >> shift; size && chunk <= (end - 1) >> shift; ++chunk) {
        uint64_t low = chunk << shift, from = start > low ? start : low, to = end < low + chunk_size ? end : low + chunk_size;
        uintptr_t at = bytes + (uintptr_t)(from - start);
        if (from == low && to == low + chunk_size && !(at & mask) && !window->slot[chunk]) {
            window->host->hold(window->host->context, at);
            window->slot[chunk] = at;
            memset(&window->pages[from / PAGE], (int)bits, (size_t)(chunk_size / PAGE));
        } else {
            if (guest_paged_apart_reserve(window, (size_t)((to - from) / PAGE))) {
                guest_paged_unmap(window, start, end - start);
                return -LINUX_ENOMEM;
            }
            if (!window->slot[chunk]) window->slot[chunk] = window->host->zero; // a chunk with a page mapped has a slot
            for (uint64_t page = from / PAGE; page < to / PAGE; ++page)
                guest_paged_apart_set(window, page, at + (uintptr_t)(page * PAGE - from), bits);
        }
        settle(window, chunk);
    }
    return 0;
}

void guest_paged_borrow(GuestPaged *window, uint64_t start, uintptr_t bytes) {
    uint64_t chunk = start >> window->view.shift;
    if (window->slot[chunk]) let_go(window, window->slot[chunk]);
    if (bytes && bytes != window->host->zero) window->host->hold(window->host->context, bytes);
    window->slot[chunk] = bytes;
    settle(window, chunk);
}

void guest_paged_clear(GuestPaged *window) {
    for (uint64_t chunk = 0; chunk < window->used; ++chunk)
        if (window->slot[chunk]) guest_paged_unmap(window, chunk << window->view.shift, chunk_bytes(window));
}
