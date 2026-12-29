// The bands of a paged guest address space (guest_paged_bands.h).

#include "guest_paged_bands.h"

#include <stdlib.h>
#include <string.h>

// What other threads read (guest_paged_bands.h) is written and read atomically: a pointer is
// published once what it points to is whole (release, acquire), and `changes` is a sequence lock.
#define LOAD(at) __atomic_load_n(at, __ATOMIC_ACQUIRE)
#define STORE(at, value) __atomic_store_n(at, value, __ATOMIC_RELEASE)

void guest_paged_bands_init(GuestPagedBands *bands, const GuestPagedHost *host, unsigned chunk_shift,
                            unsigned band_shift) {
    *bands = (GuestPagedBands){.host = host, .chunk_shift = chunk_shift, .band_shift = band_shift};
}

// A band's key, its base >> band_shift: written while other threads may read it (guest_paged_bands.h).
static uint32_t key_of(const GuestPagedBand *band) { return __atomic_load_n(&band->key, __ATOMIC_RELAXED); }

static size_t home(size_t slots, uint32_t key) {
    return (size_t)(((uint64_t)key * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (slots - 1);
}

static GuestPagedBand *probe(const GuestPagedBandTable *table, uint32_t key) {
    size_t mask = table->slots - 1;
    for (size_t at = home(table->slots, key), seen = 0; seen <= mask; at = (at + 1) & mask, ++seen) {
        GuestPagedBand *band = LOAD(&table->slot[at]);
        if (!band || key_of(band) == key) return band;
    }
    return NULL; // only a reader that raced the table's change goes round it: it looks again
}

GuestPagedBand *guest_paged_bands_find(const GuestPagedBands *bands, uint64_t guest) {
    if (guest >> bands->band_shift > UINT32_MAX) return NULL; // no band is there (guest_paged_bands_make)
    uint32_t key = (uint32_t)(guest >> bands->band_shift);
#ifdef GUEST_PAGED_BANDS_FIND_ONCE
    // What find would be without its sequence lock: tests/core/test_guest_paged_bands.c builds the
    // bands so too, and sees its readers miss bands that were there all along.
    const GuestPagedBandTable *table = LOAD(&bands->table);
    return table ? probe(table, key) : NULL;
#else
    for (;;) {
        unsigned before = LOAD(&bands->changes);
        const GuestPagedBandTable *table = LOAD(&bands->table);
        GuestPagedBand *band = table && !(before & 1) ? probe(table, key) : NULL;
        if (band) return band;
#if !defined(__SANITIZE_THREAD__)
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
        if (!(before & 1) && __atomic_load_n(&bands->changes, __ATOMIC_ACQUIRE) == before) return NULL;
    }
#endif
}

uint64_t guest_paged_band_base(const GuestPagedBands *bands, const GuestPagedBand *band) {
    return (uint64_t)key_of(band) << bands->band_shift;
}

static void place(GuestPagedBandTable *table, GuestPagedBand *band) {
    size_t mask = table->slots - 1, at = home(table->slots, key_of(band));
    while (table->slot[at]) at = (at + 1) & mask;
    STORE(&table->slot[at], band);
}

// Room for one more band in the table (at most half full) and the list: larger ones, published once
// whole, the old ones retired. 0 or -1.
static int room(GuestPagedBands *bands) {
    GuestPagedBandTable *table = bands->table;
    size_t slots = table ? table->slots : 0;
    if (2 * (bands->count + 1) > slots) {
        slots = slots ? 2 * slots : 16;
        GuestPagedBandTable *grown = calloc(1, sizeof(*grown) + slots * sizeof(grown->slot[0]));
        if (!grown) return -1;
        grown->slots = slots;
        grown->retired = table;
        for (size_t i = 0; i < bands->count; ++i) place(grown, bands->list->band[i]);
        STORE(&bands->table, grown);
    }
    GuestPagedBandList *list = bands->list;
    if (!list || bands->count == list->capacity) {
        size_t capacity = list ? 2 * list->capacity : 8;
        GuestPagedBandList *grown = calloc(1, sizeof(*grown) + capacity * sizeof(grown->band[0]));
        if (!grown) return -1;
        grown->capacity = capacity;
        grown->retired = list;
        if (list) memcpy(grown->band, list->band, bands->count * sizeof(list->band[0]));
        STORE(&bands->list, grown);
    }
    return 0;
}

GuestPagedBand *guest_paged_bands_make(GuestPagedBands *bands, uint64_t guest) {
    if (guest >> bands->band_shift > UINT32_MAX) return NULL; // past what a key holds
    GuestPagedBand *band = guest_paged_bands_find(bands, guest);
    if (band) return band;
    if (room(bands)) return NULL;
    uint64_t size = UINT64_C(1) << bands->band_shift;
    band = bands->spare;
    if (band) {
        bands->spare = band->next_spare;
        guest_paged_destroy(&band->paged); // made anew below
    } else {
        band = calloc(1, sizeof(*band));
        if (!band) return NULL;
        band->tables = calloc(1, guest_paged_table_bytes(bands->chunk_shift, size));
        if (!band->tables) {
            free(band);
            return NULL;
        }
    }
    // A spare band may still be looked at (guest_paged_bands.h): its key changes atomically.
    __atomic_store_n(&band->key, (uint32_t)(guest >> bands->band_shift), __ATOMIC_RELAXED);
    band->next_spare = NULL;
    guest_paged_init(&band->paged, bands->host, bands->chunk_shift, size, band->tables);
    band->number = bands->count;
    STORE(&bands->list->band[bands->count], band);
    STORE(&bands->count, bands->count + 1); // after the list that has room for it (room)
    place(bands->table, band);
    return band;
}

// Takes `band` out of the table: the bands after it in its run move back where their probe allows
// (deletion without tombstones), with `changes` odd meanwhile.
static void take_out(GuestPagedBands *bands, const GuestPagedBand *band) {
    GuestPagedBandTable *table = bands->table;
    size_t mask = table->slots - 1, hole = home(table->slots, key_of(band));
    while (table->slot[hole] != band) hole = (hole + 1) & mask;
    __atomic_store_n(&bands->changes, bands->changes + 1, __ATOMIC_RELEASE);
#if !defined(__SANITIZE_THREAD__)
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    STORE(&table->slot[hole], NULL);
    for (size_t at = (hole + 1) & mask; table->slot[at]; at = (at + 1) & mask) {
        size_t want = home(table->slots, key_of(table->slot[at]));
        // It may fill the hole when the hole lies between where it wants to be and where it is.
        if (((at - want) & mask) >= ((at - hole) & mask)) {
            STORE(&table->slot[hole], table->slot[at]);
            STORE(&table->slot[at], NULL);
            hole = at;
        }
    }
    STORE(&bands->changes, bands->changes + 1);
}

int guest_paged_bands_settle(GuestPagedBands *bands, GuestPagedBand *band) {
    if (!band || !guest_paged_empty(&band->paged)) return 0;
    take_out(bands, band);
    GuestPagedBand *last = bands->list->band[bands->count - 1];
    STORE(&bands->list->band[band->number], last);
    last->number = band->number;
    STORE(&bands->count, bands->count - 1);
    band->next_spare = bands->spare;
    bands->spare = band;
    return 1;
}

static void unmap_in(GuestPagedBands *bands, GuestPagedBand *band, uint64_t start, uint64_t end) {
    uint64_t base = guest_paged_band_base(bands, band), last = base + band->paged.view.size;
    if (start < base) start = base;
    if (end > last) end = last;
    if (start >= end) return;
    guest_paged_unmap(&band->paged, start - base, end - start);
    guest_paged_bands_settle(bands, band);
}

void guest_paged_bands_unmap(GuestPagedBands *bands, uint64_t start, uint64_t size) {
    if (!size) return;
    uint64_t end = start + size, first = start >> bands->band_shift, last = (end - 1) >> bands->band_shift;
    if (last - first >= bands->count) { // no more bands than places for one: each band there is
        // From the last: one that goes has its number taken by the last, which has been looked at.
        for (size_t i = bands->count; i-- > 0;) unmap_in(bands, bands->list->band[i], start, end);
        return;
    }
    for (uint64_t at = first; at <= last; ++at) {
        GuestPagedBand *band = guest_paged_bands_find(bands, at << bands->band_shift);
        if (band) unmap_in(bands, band, start, end);
    }
}

size_t guest_paged_bands_count(const GuestPagedBands *bands) { return LOAD(&bands->count); }

GuestPagedBand *guest_paged_bands_at(const GuestPagedBands *bands, size_t number) {
    size_t count = LOAD(&bands->count);
    const GuestPagedBandList *list = LOAD(&bands->list); // after the count: at least as large
    return number < count ? LOAD(&list->band[number]) : NULL;
}

void guest_paged_bands_clear(GuestPagedBands *bands) {
    for (size_t i = 0; i < bands->count; ++i) {
        guest_paged_clear(&bands->list->band[i]->paged);
        guest_paged_destroy(&bands->list->band[i]->paged);
        free(bands->list->band[i]->tables);
        free(bands->list->band[i]);
    }
    while (bands->spare) {
        GuestPagedBand *next = bands->spare->next_spare;
        guest_paged_destroy(&bands->spare->paged);
        free(bands->spare->tables);
        free(bands->spare);
        bands->spare = next;
    }
    for (GuestPagedBandTable *table = bands->table, *next; table; table = next) {
        next = table->retired;
        free(table);
    }
    for (GuestPagedBandList *list = bands->list, *next; list; list = next) {
        next = list->retired;
        free(list);
    }
    guest_paged_bands_init(bands, bands->host, bands->chunk_shift, bands->band_shift);
}
