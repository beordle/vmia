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

static size_t home(const GuestPagedBands *bands, size_t slots, uint64_t base) {
    uint64_t number = base >> bands->band_shift;
    return (size_t)((number * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (slots - 1);
}

static GuestPagedBand *probe(const GuestPagedBands *bands, const GuestPagedBandTable *table, uint64_t base) {
    size_t mask = table->slots - 1;
    for (size_t at = home(bands, table->slots, base), seen = 0; seen <= mask; at = (at + 1) & mask, ++seen) {
        GuestPagedBand *band = LOAD(&table->slot[at]);
        if (!band || band->base == base) return band;
    }
    return NULL; // only a reader that raced the table's change goes round it: it looks again
}

GuestPagedBand *guest_paged_bands_find(const GuestPagedBands *bands, uint64_t guest) {
    uint64_t base = guest & ~((UINT64_C(1) << bands->band_shift) - 1);
    for (;;) {
        unsigned before = LOAD(&bands->changes);
        const GuestPagedBandTable *table = LOAD(&bands->table);
        GuestPagedBand *band = table && !(before & 1) ? probe(bands, table, base) : NULL;
        if (band) return band;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(before & 1) && __atomic_load_n(&bands->changes, __ATOMIC_RELAXED) == before) return NULL;
    }
}

static void place(const GuestPagedBands *bands, GuestPagedBandTable *table, GuestPagedBand *band) {
    size_t mask = table->slots - 1, at = home(bands, table->slots, band->base);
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
        for (size_t i = 0; i < bands->count; ++i) place(bands, grown, bands->list->band[i]);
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
    GuestPagedBand *band = guest_paged_bands_find(bands, guest);
    if (band) return band;
    if (room(bands)) return NULL;
    uint64_t size = UINT64_C(1) << bands->band_shift;
    band = bands->spare;
    if (band) {
        bands->spare = band->next_spare;
    } else {
        band = calloc(1, sizeof(*band));
        if (!band) return NULL;
        band->tables = calloc(1, guest_paged_table_bytes(bands->chunk_shift, size));
        if (!band->tables) {
            free(band);
            return NULL;
        }
    }
    band->base = guest & ~(size - 1);
    band->next_spare = NULL;
    guest_paged_init(&band->paged, bands->host, bands->chunk_shift, size, band->tables);
    band->number = bands->count;
    STORE(&bands->list->band[bands->count], band);
    STORE(&bands->count, bands->count + 1); // after the list that has room for it (room)
    place(bands, bands->table, band);
    return band;
}

// Takes `band` out of the table: the bands after it in its run move back where their probe allows
// (deletion without tombstones), with `changes` odd meanwhile.
static void take_out(GuestPagedBands *bands, const GuestPagedBand *band) {
    GuestPagedBandTable *table = bands->table;
    size_t mask = table->slots - 1, hole = home(bands, table->slots, band->base);
    while (table->slot[hole] != band) hole = (hole + 1) & mask;
    __atomic_store_n(&bands->changes, bands->changes + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    STORE(&table->slot[hole], NULL);
    for (size_t at = (hole + 1) & mask; table->slot[at]; at = (at + 1) & mask) {
        size_t want = home(bands, table->slots, table->slot[at]->base);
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

size_t guest_paged_bands_count(const GuestPagedBands *bands) { return LOAD(&bands->count); }

GuestPagedBand *guest_paged_bands_at(const GuestPagedBands *bands, size_t number) {
    size_t count = LOAD(&bands->count);
    const GuestPagedBandList *list = LOAD(&bands->list); // after the count: at least as large
    return number < count ? LOAD(&list->band[number]) : NULL;
}

void guest_paged_bands_clear(GuestPagedBands *bands) {
    for (size_t i = 0; i < bands->count; ++i) {
        guest_paged_clear(&bands->list->band[i]->paged);
        free(bands->list->band[i]->tables);
        free(bands->list->band[i]);
    }
    while (bands->spare) {
        GuestPagedBand *next = bands->spare->next_spare;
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
