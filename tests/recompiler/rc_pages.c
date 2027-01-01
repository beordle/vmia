#include "rc_pages.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { RANGES = 8, LEVELS = 64 };
#define NONE UINT32_MAX

static struct { uint64_t at, end; size_t first; } ranges[RANGES];
static size_t nranges, npages;

// A page written, and who wrote it before: `outer` is the entry an enclosing level has for it.
typedef struct Entry {
    uint32_t page, outer, kept; // `kept`: where its bytes are, in pages of `store`
} Entry;
static Entry *entries;
static uint32_t *entry_of; // by page: the innermost entry for it, or NONE
static uint32_t *spare;    // places of `store` that are free
static size_t nspare, nstore;
static unsigned char *store;
static size_t from[LEVELS + 1], nentries;
static int level;

static void fail(const char *what) {
    fprintf(stderr, "rc_pages: %s\n", what);
    _Exit(125);
}

static void protect(uint64_t at, uint64_t bytes, int writable) {
    if (mprotect((void *)(uintptr_t)at, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ)) fail("mprotect failed");
}

static uint64_t address_of(uint32_t page) {
    size_t r = 0;
    while (r + 1 < nranges && ranges[r + 1].first <= page) ++r;
    return ranges[r].at + (uint64_t)(page - ranges[r].first) * PAGE_BYTES;
}

static uint32_t page_of(uint64_t address) {
    for (size_t r = 0; r < nranges; ++r)
        if (address >= ranges[r].at && address < ranges[r].end) return (uint32_t)(ranges[r].first + (address - ranges[r].at) / PAGE_BYTES);
    return NONE;
}

static void *reserve(size_t bytes) {
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

int pages_init(const uint64_t (*r)[2], size_t n) {
    if (n > RANGES) return -1;
    for (size_t i = 0; i < n; ++i) {
        ranges[i].at = r[i][0], ranges[i].end = r[i][1], ranges[i].first = npages;
        npages += (size_t)((r[i][1] - r[i][0]) / PAGE_BYTES);
    }
    nranges = n;
    // At most every page at every level; only what is used is ever there.
    size_t most = npages * LEVELS;
    entries = reserve(most * sizeof *entries), entry_of = reserve(npages * sizeof *entry_of);
    spare = reserve(most * sizeof *spare), store = reserve(most * PAGE_BYTES);
    if (!entries || !entry_of || !spare || !store) return -1;
    memset(entry_of, 0xff, npages * sizeof *entry_of);
    return 0;
}

int pages_begun(void) { return level; }

void pages_begin(void) {
    if (!nranges || level == LEVELS) fail("begun too deep, or before pages_init");
    if (!level) {
        for (size_t r = 0; r < nranges; ++r) protect(ranges[r].at, ranges[r].end - ranges[r].at, 0);
    } else { // what the enclosing level did not write is protected still
        for (size_t e = from[level], next; e < nentries; e = next) {
            uint64_t at = address_of(entries[e].page);
            for (next = e + 1; next < nentries && address_of(entries[next].page) == at + (next - e) * PAGE_BYTES;) ++next; // a stretch at once
            protect(at, (next - e) * PAGE_BYTES, 0);
        }
    }
    from[++level] = nentries;
}

void pages_end(void) {
    if (!level) fail("ended and not begun");
    size_t kept = from[level];
    --level;
    for (size_t e = from[level + 1]; e < nentries; ++e) {
        Entry x = entries[e];
        int had = x.outer != NONE && level && x.outer >= from[level]; // the enclosing level has the page as it was for it
        if (level && !had) {
            entry_of[x.page] = (uint32_t)kept;
            entries[kept++] = x;
        } else {
            entry_of[x.page] = x.outer;
            spare[nspare++] = x.kept;
        }
    }
    nentries = kept;
    if (!level)
        for (size_t r = 0; r < nranges; ++r) protect(ranges[r].at, ranges[r].end - ranges[r].at, 1);
}

static void write_to(uint32_t page) {
    uint32_t e = entry_of[page];
    if (e != NONE && e >= from[level]) return; // this level's already
    Entry x = {page, e, nspare ? spare[--nspare] : (uint32_t)nstore++};
    memcpy(store + (size_t)x.kept * PAGE_BYTES, (const void *)(uintptr_t)address_of(page), PAGE_BYTES);
    entry_of[page] = (uint32_t)nentries;
    entries[nentries++] = x;
}

int pages_fault(const void *address) {
    uint32_t page = level ? page_of((uint64_t)(uintptr_t)address) : NONE;
    if (page == NONE) return 0;
    write_to(page);
    protect(address_of(page), PAGE_BYTES, 1);
    return 1;
}

void pages_touch(uint64_t at, uint64_t bytes) {
    for (size_t r = 0; level && r < nranges; ++r) {
        uint64_t a = at > ranges[r].at ? at : ranges[r].at, end = at + bytes < at || at + bytes > ranges[r].end ? ranges[r].end : at + bytes;
        if (a >= end) continue;
        a &= ~(uint64_t)(PAGE_BYTES - 1), end = (end + PAGE_BYTES - 1) & ~(uint64_t)(PAGE_BYTES - 1);
        for (uint64_t p = a; p < end; p += PAGE_BYTES) write_to(page_of(p));
        protect(a, end - a, 1);
    }
}

size_t pages_written(void) { return nentries - from[level]; }
uint64_t pages_at(size_t i) { return address_of(entries[from[level] + i].page); }
const unsigned char *pages_before(size_t i) { return store + (size_t)entries[from[level] + i].kept * PAGE_BYTES; }
size_t pages_find(uint64_t address) {
    uint32_t page = page_of(address), e = page == NONE ? NONE : entry_of[page];
    return e == NONE || e < from[level] ? SIZE_MAX : e - from[level];
}

// (A page an enclosed level wrote and this one had written before may be protected again: writing
// to it fails once more and goes on.)
void pages_restore(void) {
    for (size_t i = 0; i < pages_written(); ++i) memcpy((void *)(uintptr_t)pages_at(i), pages_before(i), PAGE_BYTES);
}

int pages_keep(PagesImage *image) {
    image->n = pages_written();
    if (!(image->bytes = malloc(image->n ? image->n * PAGE_BYTES : 1))) return -1;
    for (size_t i = 0; i < image->n; ++i) memcpy(image->bytes + i * PAGE_BYTES, (const void *)(uintptr_t)pages_at(i), PAGE_BYTES);
    return 0;
}

int pages_complete(PagesImage *image) {
    size_t n = pages_written();
    if (n == image->n) return 0;
    unsigned char *p = realloc(image->bytes, n * PAGE_BYTES);
    if (!p) return -1;
    image->bytes = p;
    for (size_t i = image->n; i < n; ++i) memcpy(p + i * PAGE_BYTES, pages_before(i), PAGE_BYTES);
    image->n = n;
    return 0;
}

void pages_put(const PagesImage *image) {
    for (size_t i = 0; i < image->n; ++i) memcpy((void *)(uintptr_t)pages_at(i), image->bytes + i * PAGE_BYTES, PAGE_BYTES);
}
