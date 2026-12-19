// The bands of a paged guest address space (core/mm/guest_paged_bands.h): found by base however many
// there are, made and gone as things are mapped and unmapped in them, their numbers kept dense, the
// tables of one that went zero for the next; found by other threads while one makes them and they
// go (vmia-mt.wasm's readers on their way past translated code); and guest_paged_map_unmapped
// (core/mm/guest_paged.h), which maps the pages an inaccessible reservation left out of the tables,
// all or none of them.

#include "check.h"
#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"
#include "core/mm/guest_paged_bands.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { SHIFT = 16, CHUNK = 1 << SHIFT, PAGE = 4096, BAND_SHIFT = 20, BAND = 1 << BAND_SHIFT, POOL = 8 };

static unsigned char *pool, *zero;
static int holders[POOL], limit = POOL;

static int number(uintptr_t chunk) { return (int)((chunk - (uintptr_t)pool) / CHUNK); }

static uintptr_t copy(void *context, uintptr_t from) {
    (void)context;
    int used = 0;
    for (int i = 0; i < POOL; ++i) used += holders[i] != 0;
    for (int i = 0; i < POOL && used < limit; ++i)
        if (!holders[i]) {
            holders[i] = 1;
            memcpy(pool + (size_t)i * CHUNK, (const void *)from, CHUNK);
            return (uintptr_t)(pool + (size_t)i * CHUNK);
        }
    return 0;
}

static void hold(void *context, uintptr_t chunk) {
    (void)context;
    ++holders[number(chunk)];
}

static void give(void *context, uintptr_t chunk) {
    (void)context;
    --holders[number(chunk)];
}

static int shared(void *context, uintptr_t chunk) {
    (void)context;
    return holders[number(chunk)] > 1;
}

static void clear(void *context, uintptr_t at, size_t size) {
    (void)context;
    memset((void *)at, 0, size);
}

static void dirty(void *context, uintptr_t at, size_t size) { (void)context, (void)at, (void)size; }

static GuestPagedHost host = {0, copy, hold, give, shared, clear, dirty, NULL};

static int all_zero(const void *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (((const unsigned char *)bytes)[i]) return 0;
    return 1;
}

// The base of band i of the test: spread over 47 bits, many of them in the same home slot's run.
static uint64_t base_of(unsigned i) { return (UINT64_C(1) << 32) + (uint64_t)i * 37 * BAND; }

static int in_use(void) {
    int count = 0;
    for (int i = 0; i < POOL; ++i) count += holders[i] != 0;
    return count;
}

// Other threads find the bands that stay while one thread makes bands among them and lets them go,
// over and over, and the table grows: a band that goes closes up its run in the table, which moves
// those after it, and a reader then must not miss one that was there all along.
enum { STAYING = 256, READERS = 3 };
static GuestPagedBands crowd;
static int writing;
static unsigned long missed, looked;

static void *reader(void *unused) {
    (void)unused;
    unsigned long miss = 0, look = 0;
    while (__atomic_load_n(&writing, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < STAYING; ++i, ++look) {
            const GuestPagedBand *band = guest_paged_bands_find(&crowd, base_of(2 * i) + PAGE);
            miss += !band || band->base != base_of(2 * i);
        }
        size_t count = guest_paged_bands_count(&crowd);
        for (size_t n = 0; n < count; ++n) (void)guest_paged_bands_at(&crowd, n);
    }
    __atomic_fetch_add(&missed, miss, __ATOMIC_RELAXED);
    __atomic_fetch_add(&looked, look, __ATOMIC_RELAXED);
    return NULL;
}

static void concurrent(void) {
    guest_paged_bands_init(&crowd, &host, SHIFT, BAND_SHIFT);
    for (unsigned i = 0; i < STAYING; ++i) CHECK(guest_paged_bands_make(&crowd, base_of(2 * i)) != NULL);
    writing = 1;
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i) CHECK_EQ(pthread_create(&threads[i], NULL, reader, NULL), 0);
    // The bands that come and go lie between those that stay (base_of(2 * i + 1)): in their runs.
    for (unsigned round = 0; round < 400; ++round) {
        unsigned many = round < 8 ? 64u << round : 512; // the table grows meanwhile
        if (many > 4096) many = 4096;
        for (unsigned i = 0; i < many; ++i) CHECK(guest_paged_bands_make(&crowd, base_of(2 * i + 1)) != NULL);
        for (unsigned i = 0; i < many; ++i)
            CHECK_EQ(guest_paged_bands_settle(&crowd, guest_paged_bands_find(&crowd, base_of(2 * i + 1))), 1);
    }
    __atomic_store_n(&writing, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < READERS; ++i) pthread_join(threads[i], NULL);
    CHECK(looked > 0);
    CHECK_EQ(missed, 0);
    CHECK_EQ(guest_paged_bands_count(&crowd), STAYING);
    guest_paged_bands_clear(&crowd);
}

int main(void) {
    pool = aligned_alloc(CHUNK, (size_t)POOL * CHUNK);
    zero = aligned_alloc(CHUNK, CHUNK);
    memset(zero, 0, CHUNK);
    host.zero = (uintptr_t)zero;
    const unsigned RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
    enum { COUNT = 3000 };

    GuestPagedBands bands;
    guest_paged_bands_init(&bands, &host, SHIFT, BAND_SHIFT);
    CHECK(!guest_paged_bands_find(&bands, base_of(0)));
    CHECK(!guest_paged_bands_at(&bands, 0));

    // Many bands: each found by any address in it, numbered in the order they came.
    for (unsigned i = 0; i < COUNT; ++i) {
        GuestPagedBand *band = guest_paged_bands_make(&bands, base_of(i) + (i % BAND));
        CHECK(band != NULL);
        if (!band) return 1;
        CHECK_EQ(band->base, base_of(i));
        CHECK_EQ(band->number, i);
        CHECK(guest_paged_empty(&band->paged));
    }
    CHECK_EQ(bands.count, COUNT);
    CHECK(2 * bands.count <= bands.table->slots);
    int found = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        GuestPagedBand *band = guest_paged_bands_find(&bands, base_of(i) + BAND - 1);
        found += band && band->base == base_of(i) && guest_paged_bands_at(&bands, band->number) == band;
        found -= guest_paged_bands_find(&bands, base_of(i) + BAND) != NULL; // the gap after it: none
    }
    CHECK_EQ(found, COUNT);
    CHECK(guest_paged_bands_make(&bands, base_of(7)) == guest_paged_bands_find(&bands, base_of(7)));
    CHECK_EQ(bands.count, COUNT);

    // Something mapped in a band keeps it; once nothing is, it goes.
    GuestPagedBand *band = guest_paged_bands_find(&bands, base_of(5));
    CHECK_EQ(guest_paged_map(&band->paged, CHUNK, 2 * PAGE, RW), 0);
    CHECK(!guest_paged_empty(&band->paged));
    CHECK_EQ(guest_paged_bands_settle(&bands, band), 0);
    CHECK(guest_paged_bands_find(&bands, base_of(5)) == band);
    guest_paged_unmap(&band->paged, CHUNK, 2 * PAGE);
    CHECK(guest_paged_empty(&band->paged));
    CHECK_EQ(guest_paged_bands_settle(&bands, band), 1);
    CHECK(!guest_paged_bands_find(&bands, base_of(5)));
    CHECK_EQ(bands.count, COUNT - 1);
    CHECK(bands.spare == band);
    CHECK(all_zero(band->tables, guest_paged_table_bytes(SHIFT, BAND)));

    // Every third band goes: the others are still found (the table's runs closed up behind each),
    // the numbers stay dense.
    for (unsigned i = 0; i < COUNT; i += 3) {
        GuestPagedBand *gone = guest_paged_bands_find(&bands, base_of(i));
        if (gone) CHECK_EQ(guest_paged_bands_settle(&bands, gone), 1);
    }
    found = 0;
    int missing = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        GuestPagedBand *it = guest_paged_bands_find(&bands, base_of(i));
        if (i % 3 == 0 || i == 5) missing += !it;
        else found += it && it->base == base_of(i);
    }
    CHECK_EQ(missing, COUNT / 3 + 1);
    CHECK_EQ(found, COUNT - COUNT / 3 - 1);
    int dense = 1;
    for (size_t n = 0; n < bands.count; ++n) dense &= guest_paged_bands_at(&bands, n)->number == n;
    CHECK(dense);
    // The next band takes a spare one's tables, zero.
    GuestPagedBand *again = guest_paged_bands_make(&bands, base_of(3));
    CHECK(again != NULL && again->base == base_of(3));
    CHECK(guest_paged_empty(&again->paged));

    // An inaccessible reservation left out of the tables, brought in: what was mapped stays as it
    // was, the rest is zeroes that allow what is asked.
    GuestPaged *w = &again->paged;
    CHECK_EQ(guest_paged_map(w, 0, 2 * PAGE, RW), 0);
    CHECK_EQ(guest_paged_own(w, 0, PAGE), (uint64_t)PAGE);
    ((unsigned char *)w->slot[0])[100] = 9;
    CHECK_EQ(guest_paged_map_unmapped(w, 0, 3 * CHUNK, 0), 0);
    CHECK_EQ(w->pages[0], GUEST_WINDOW_PAGE_MAPPED | RW);
    CHECK_EQ(w->pages[2], GUEST_WINDOW_PAGE_MAPPED);
    CHECK_EQ(w->pages[3 * CHUNK / PAGE - 1], GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_COPY); // zeroes
    CHECK_EQ(w->pages[3 * CHUNK / PAGE], 0);
    CHECK_EQ(((unsigned char *)w->slot[0])[100], 9);
    CHECK_EQ(w->slot[1], (uintptr_t)zero);
    guest_paged_unmap(w, 0, 3 * CHUNK);
    CHECK(guest_paged_empty(w));

    // It fails as a whole: chunk 0 has nothing mapped (zeroes do), chunk 1 is shared with another
    // window and has a page unmapped, which takes a copy that there is no memory for. Chunk 0 is left
    // out of the tables again.
    GuestPagedBand *other = guest_paged_bands_make(&bands, base_of(1000));
    GuestPaged *o = &other->paged;
    CHECK_EQ(guest_paged_map(o, CHUNK, CHUNK, RW), 0);
    CHECK_EQ(guest_paged_own(o, CHUNK, PAGE), (uint64_t)PAGE);
    ((unsigned char *)o->slot[1])[0] = 5;
    CHECK_EQ(guest_paged_map(w, CHUNK, CHUNK, RW), 0);
    CHECK_EQ(guest_paged_fork(w, o, CHUNK, CHUNK), 0);
    CHECK_EQ(w->slot[1], o->slot[1]);
    guest_paged_unmap(w, CHUNK + 2 * PAGE, PAGE);
    limit = in_use();
    CHECK_EQ(guest_paged_map_unmapped(w, 0, 2 * CHUNK, RW), -LINUX_ENOMEM);
    CHECK_EQ(w->pages[0], 0);
    CHECK_EQ(w->slot[0], 0);
    CHECK_EQ(w->pages[CHUNK / PAGE + 2], 0);
    CHECK_EQ(w->pages[CHUNK / PAGE], GUEST_WINDOW_PAGE_MAPPED | RW | GUEST_WINDOW_PAGE_COPY);
    limit = POOL;
    CHECK_EQ(guest_paged_map_unmapped(w, 0, 2 * CHUNK, RW), 0);
    CHECK_EQ(((unsigned char *)w->slot[1])[0], 5);
    CHECK(all_zero((const void *)(w->slot[1] + 2 * PAGE), PAGE));

    guest_paged_bands_clear(&bands);
    CHECK_EQ(in_use(), 0);
    concurrent();

    guest_paged_bands_clear(&bands);
    CHECK_EQ(bands.count, 0);
    CHECK(!bands.spare);
    CHECK_EQ(in_use(), 0);
    free(pool);
    free(zero);
    return check_result();
}
