// The bands of a paged guest address space (core/mm/guest_paged_bands.h): found by base however many
// there are, made and gone as things are mapped and unmapped in them, their numbers kept dense, the
// tables of one that went zero for the next; found by other threads while one makes them and they
// go (vmia-mt.wasm's readers on their way past translated code), which a second build of the bands
// without find's retry shows the test does exercise, and while the table grows under the readers
// to 16384 slots, again and again; and guest_paged_map_unmapped
// (core/mm/guest_paged.h), which maps the pages an inaccessible reservation left out of the tables,
// all or none of them.

#include "check.h"
#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"
#include "core/mm/guest_paged_bands.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

// The bands once more, renamed, their find without its retry (GUEST_PAGED_BANDS_FIND_ONCE): the
// concurrent case must see its readers miss with them, or it does not test what the retry is for.
// Its static functions (home) are this file's too.
#define guest_paged_bands_init once_init
#define guest_paged_bands_find once_find
#define guest_paged_band_base once_base
#define guest_paged_bands_make once_make
#define guest_paged_bands_settle once_settle
#define guest_paged_bands_count once_count
#define guest_paged_bands_at once_at
#define guest_paged_bands_clear once_clear
#define guest_paged_bands_unmap once_unmap
#define GUEST_PAGED_BANDS_FIND_ONCE
#include "core/mm/guest_paged_bands.c" // NOLINT(bugprone-suspicious-include): the second build, renamed
#undef GUEST_PAGED_BANDS_FIND_ONCE
#undef guest_paged_bands_init
#undef guest_paged_bands_find
#undef guest_paged_band_base
#undef guest_paged_bands_make
#undef guest_paged_bands_settle
#undef guest_paged_bands_count
#undef guest_paged_bands_at
#undef guest_paged_bands_clear
#undef guest_paged_bands_unmap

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

static GuestPagedHost host = {0, copy, hold, give, shared, clear, dirty, NULL, NULL, NULL};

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

// Other threads find bands while one thread takes bands out and makes them, over and over, and the
// table grows: a band that goes closes up its run in the table, which moves those after it back, and
// a reader must not miss one that was there all the time it looked. All the bands share one home
// slot (keys chosen so for any table up to HOME_SLOTS), so they are one run of RUN, and the band
// that goes is always the first of it: each time, every other band moves, while the readers walk
// that run. A band's `epoch` is odd while it is not there; a reader counts a miss only where it was
// there, the same epoch, before and after the lookup.
enum { RUN = 192, READERS = 3, HOME_SLOTS = 4096, ROUNDS = 20000 };

typedef struct {
    const char *name;
    void (*init)(GuestPagedBands *, const GuestPagedHost *, unsigned, unsigned);
    GuestPagedBand *(*find)(const GuestPagedBands *, uint64_t);
    uint64_t (*base)(const GuestPagedBands *, const GuestPagedBand *);
    GuestPagedBand *(*make)(GuestPagedBands *, uint64_t);
    int (*settle)(GuestPagedBands *, GuestPagedBand *);
    size_t (*count)(const GuestPagedBands *);
    GuestPagedBand *(*at)(const GuestPagedBands *, size_t);
    void (*clear)(GuestPagedBands *);
} Bands;

static const Bands retried = {"with the retry",       guest_paged_bands_init,   guest_paged_bands_find,
                              guest_paged_band_base,  guest_paged_bands_make,   guest_paged_bands_settle,
                              guest_paged_bands_count, guest_paged_bands_at,    guest_paged_bands_clear};
static const Bands unretried = {"without the retry", once_init, once_find,  once_base, once_make,
                                once_settle,         once_count, once_at, once_clear};

static const Bands *crowd_of;
static GuestPagedBands crowd;
static uint64_t run_base[RUN];
static unsigned epoch[RUN];
static int writing;
static unsigned long missed, looked;

static void *reader(void *unused) {
    (void)unused;
    const Bands *ops = crowd_of;
    unsigned long look = 0;
    while (__atomic_load_n(&writing, __ATOMIC_ACQUIRE)) {
        for (unsigned i = RUN; i-- > 0;) { // the far end of the run first: the longest walks
            unsigned before = __atomic_load_n(&epoch[i], __ATOMIC_SEQ_CST);
            if (before & 1) continue;
            const GuestPagedBand *band = ops->find(&crowd, run_base[i] + PAGE);
            int wrong = !band || ops->base(&crowd, band) != run_base[i];
#if !defined(__SANITIZE_THREAD__)
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
            if (__atomic_load_n(&epoch[i], __ATOMIC_SEQ_CST) != before) continue;
            ++look;
            if (wrong) __atomic_fetch_add(&missed, 1, __ATOMIC_RELAXED);
        }
        size_t count = ops->count(&crowd);
        for (size_t n = 0; n < count; ++n) (void)ops->at(&crowd, n);
    }
    __atomic_fetch_add(&looked, look, __ATOMIC_RELAXED);
    return NULL;
}

// Takes the first band of the run out and makes it again (at the end of the run), `rounds` times,
// or until a reader missed when `until_missed`. How many lookups missed.
static unsigned long churn(const Bands *ops, unsigned long rounds, int until_missed) {
    crowd_of = ops;
    missed = looked = 0;
    ops->init(&crowd, &host, SHIFT, BAND_SHIFT);
    for (unsigned i = 0; i < RUN; ++i) epoch[i] = 1;
    writing = 1;
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i) CHECK_EQ(pthread_create(&threads[i], NULL, reader, NULL), 0);
    for (unsigned i = 0; i < RUN; ++i) { // the table grows 16 -> 512 slots meanwhile
        CHECK(ops->make(&crowd, run_base[i]) != NULL);
        __atomic_fetch_add(&epoch[i], 1, __ATOMIC_SEQ_CST);
    }
    unsigned long round = 0;
    for (; round < rounds && !(until_missed && __atomic_load_n(&missed, __ATOMIC_RELAXED)); ++round) {
        unsigned first = (unsigned)(round % RUN);
        __atomic_fetch_add(&epoch[first], 1, __ATOMIC_SEQ_CST);
        CHECK_EQ(ops->settle(&crowd, ops->find(&crowd, run_base[first])), 1);
        CHECK(ops->make(&crowd, run_base[first]) != NULL);
        __atomic_fetch_add(&epoch[first], 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&writing, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < READERS; ++i) pthread_join(threads[i], NULL);
    CHECK_EQ(ops->count(&crowd), RUN);
    CHECK(2 * RUN <= crowd.table->slots && crowd.table->slots <= HOME_SLOTS);
    printf("bands %s: %lu rounds, %lu of %lu lookups missed\n", ops->name, round, missed, looked);
    ops->clear(&crowd);
    return missed;
}

// Other threads find bands that stay while one thread makes bands among them and lets them go, more
// each time, so that the table grows from 16 slots to 16384 meanwhile, again and again (a crowd of
// its own each time): readers that loaded a table before it was retired look in it, and those that
// loaded the next look in that, while the run they walk closes up behind bands that go. A band that
// stays was there all along: never missed. The bands that come and go lie between those that stay
// (base_of(2 * i + 1)), in their runs.
enum { STAYING = 256, GROWTHS = 6, GROWTH_ROUNDS = 12, MOST = 4096 };
static GuestPagedBands growing;
static int growing_on, growing_readers; // those that have looked every band up once
static unsigned long growing_missed, growing_looked;

static void *growing_reader(void *unused) {
    (void)unused;
    unsigned long miss = 0, look = 0;
    int begun = 0;
    while (__atomic_load_n(&growing_on, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < STAYING; ++i, ++look) {
            const GuestPagedBand *band = guest_paged_bands_find(&growing, base_of(2 * i) + PAGE);
            miss += !band || guest_paged_band_base(&growing, band) != base_of(2 * i);
        }
        size_t count = guest_paged_bands_count(&growing);
        for (size_t n = 0; n < count; ++n) (void)guest_paged_bands_at(&growing, n);
        if (!begun) __atomic_fetch_add(&growing_readers, 1, __ATOMIC_RELEASE);
        begun = 1;
    }
    __atomic_fetch_add(&growing_missed, miss, __ATOMIC_RELAXED);
    __atomic_fetch_add(&growing_looked, look, __ATOMIC_RELAXED);
    return NULL;
}

static void grow_under_readers(void) {
    unsigned retired_most = 0;
    for (unsigned growth = 0; growth < GROWTHS; ++growth) {
        guest_paged_bands_init(&growing, &host, SHIFT, BAND_SHIFT);
        for (unsigned i = 0; i < STAYING; ++i) CHECK(guest_paged_bands_make(&growing, base_of(2 * i)) != NULL);
        growing_on = 1;
        growing_readers = 0;
        pthread_t threads[READERS];
        for (int i = 0; i < READERS; ++i) CHECK_EQ(pthread_create(&threads[i], NULL, growing_reader, NULL), 0);
        while (__atomic_load_n(&growing_readers, __ATOMIC_ACQUIRE) < READERS) sched_yield(); // or it is over before they run
        for (unsigned round = 0; round < GROWTH_ROUNDS; ++round) {
            unsigned many = round < 7 ? 64u << round : MOST; // 64 to 4096: 512 slots to 16384
            if (many > MOST) many = MOST;
            for (unsigned i = 0; i < many; ++i) CHECK(guest_paged_bands_make(&growing, base_of(2 * i + 1)) != NULL);
            for (unsigned i = 0; i < many; ++i)
                CHECK_EQ(guest_paged_bands_settle(&growing, guest_paged_bands_find(&growing, base_of(2 * i + 1))), 1);
        }
        __atomic_store_n(&growing_on, 0, __ATOMIC_RELEASE);
        for (int i = 0; i < READERS; ++i) pthread_join(threads[i], NULL);
        CHECK_EQ(guest_paged_bands_count(&growing), STAYING);
        CHECK_EQ(growing.table->slots, 16384u);
        unsigned retired = 0;
        for (const GuestPagedBandTable *t = growing.table->retired; t; t = t->retired) ++retired;
        if (retired > retired_most) retired_most = retired;
        guest_paged_bands_clear(&growing);
    }
    printf("bands growing: %u times to 16384 slots (%u tables retired each), %lu of %lu lookups missed\n", GROWTHS,
           retired_most, growing_missed, growing_looked);
    CHECK(growing_looked > 0);
    CHECK_EQ(growing_missed, 0);
}

static void concurrent(void) {
    // RUN bases above 4 GiB whose keys all have the home slot of the first in a table of HOME_SLOTS
    // (and so in every smaller one).
    uint32_t key = UINT32_C(1) << (32 - BAND_SHIFT);
    size_t want = home(HOME_SLOTS, key);
    for (unsigned i = 0; i < RUN; ++key)
        if (home(HOME_SLOTS, key) == want) run_base[i++] = (uint64_t)key << BAND_SHIFT;
    // Without the retry the readers miss (they walk the run as it moves), which shows the case
    // exercises the race; with it, never. A machine where the readers happen not to miss in as many
    // rounds as the retried run has goes on until they do, or says it could not show it.
    unsigned long without = churn(&unretried, ROUNDS, 0);
    if (!without) without = churn(&unretried, 100 * ROUNDS, 1);
    CHECK(without > 0);
    CHECK_EQ(churn(&retried, ROUNDS, 0), 0);
    CHECK(looked > 0);
    grow_under_readers();
}

// The bands of `bands` with something mapped, by their place (base_of), as bits.
static unsigned mapped_bands(const GuestPagedBands *bands, unsigned count) {
    unsigned bits = 0;
    for (unsigned i = 0; i < count; ++i) {
        const GuestPagedBand *band = guest_paged_bands_find(bands, base_of(i));
        if (band && !guest_paged_empty(&band->paged)) bits |= 1u << i;
    }
    return bits;
}

// Ranges unmapped across bands: all of an address space, more places than there are bands (which are
// gone through from the last as they go), fewer, and ranges that end inside a band at either end.
static void unmap_ranges(void) {
    enum { N = 6 };
    const unsigned RW = GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
    const uint64_t last_page = BAND - PAGE, top = UINT64_C(1) << 47;
    struct {
        uint64_t start, end;
        unsigned left;    // the bands with something left
        size_t pages;     // and how many pages
    } cases[] = {
        {0, top, 0, 0},
        {base_of(0), top, 0, 0},
        {base_of(2), base_of(4), 0x33, 8},                   // whole bands, a gap between
        {base_of(1) + PAGE, base_of(4) + PAGE, 0x33, 6},     // each end inside a band
        {base_of(3), base_of(3) + BAND, 0x37, 10},           // one band, all of it
        {base_of(3) + PAGE, base_of(3) + BAND, 0x3f, 11},    // one band, not its first page
        {base_of(3) + BAND, base_of(4), 0x3f, 12},           // no band at all
        {base_of(5) + last_page, top, 0x3f, 11},
        {base_of(2), base_of(2), 0x3f, 12},                  // nothing
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; ++c) {
        GuestPagedBands bands;
        guest_paged_bands_init(&bands, &host, SHIFT, BAND_SHIFT);
        for (unsigned i = 0; i < N; ++i) { // its first page and its last
            GuestPagedBand *band = guest_paged_bands_make(&bands, base_of(i * 5 % N));
            CHECK(band != NULL);
            if (!band) return;
            CHECK_EQ(band->paged.used, 0);
            CHECK_EQ(guest_paged_map(&band->paged, 0, PAGE, RW), 0);
            CHECK_EQ(band->paged.used, 1);
            CHECK_EQ(guest_paged_map(&band->paged, last_page, PAGE, RW), 0);
            CHECK_EQ(band->paged.used, BAND / CHUNK);
        }
        guest_paged_bands_unmap(&bands, cases[c].start, cases[c].end - cases[c].start);
        CHECK_EQ(mapped_bands(&bands, N), cases[c].left);
        size_t pages = 0, dense = 1;
        for (size_t n = 0; n < guest_paged_bands_count(&bands); ++n) {
            const GuestPagedBand *band = guest_paged_bands_at(&bands, n);
            dense &= band->number == n;
            for (size_t p = 0; p < BAND / PAGE; ++p) pages += band->paged.pages[p] != 0;
        }
        CHECK(dense);
        CHECK_EQ(pages, cases[c].pages);
        CHECK_EQ(guest_paged_bands_count(&bands), (size_t)__builtin_popcount(cases[c].left)); // an empty one went
        guest_paged_bands_clear(&bands);
    }
    CHECK_EQ(in_use(), 0);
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
        CHECK_EQ(guest_paged_band_base(&bands, band), base_of(i));
        CHECK_EQ(band->number, i);
        CHECK(guest_paged_empty(&band->paged));
    }
    CHECK_EQ(bands.count, COUNT);
    CHECK(2 * bands.count <= bands.table->slots);
    int found = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        GuestPagedBand *band = guest_paged_bands_find(&bands, base_of(i) + BAND - 1);
        found += band && guest_paged_band_base(&bands, band) == base_of(i) &&
                 guest_paged_bands_at(&bands, band->number) == band;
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
        else found += it && guest_paged_band_base(&bands, it) == base_of(i);
    }
    CHECK_EQ(missing, COUNT / 3 + 1);
    CHECK_EQ(found, COUNT - COUNT / 3 - 1);
    int dense = 1;
    for (size_t n = 0; n < bands.count; ++n) dense &= guest_paged_bands_at(&bands, n)->number == n;
    CHECK(dense);
    // The next band takes a spare one's tables, zero.
    GuestPagedBand *again = guest_paged_bands_make(&bands, base_of(3));
    CHECK(again != NULL && guest_paged_band_base(&bands, again) == base_of(3));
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
    unmap_ranges();
    concurrent();

    guest_paged_bands_clear(&bands);
    CHECK_EQ(bands.count, 0);
    CHECK(!bands.spare);
    CHECK_EQ(in_use(), 0);
    free(pool);
    free(zero);
    return check_result();
}
