// The bands of a paged guest address space (guest_paged_bands.h).

#include "guest_paged_bands.h"

#include <stdlib.h>
#include <string.h>

void guest_paged_bands_init(GuestPagedBands *bands, const GuestPagedHost *host, unsigned chunk_shift,
                            unsigned band_shift) {
    *bands = (GuestPagedBands){.host = host, .chunk_shift = chunk_shift, .band_shift = band_shift};
}

static size_t home(const GuestPagedBands *bands, uint64_t base) {
    uint64_t number = base >> bands->band_shift;
    return (size_t)((number * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (bands->slots - 1);
}

GuestPagedBand *guest_paged_bands_find(const GuestPagedBands *bands, uint64_t guest) {
    if (!bands->slots) return NULL;
    uint64_t base = guest & ~((UINT64_C(1) << bands->band_shift) - 1);
    for (size_t at = home(bands, base);; at = (at + 1) & (bands->slots - 1)) {
        GuestPagedBand *band = bands->table[at];
        if (!band || band->base == base) return band;
    }
}

static void place(GuestPagedBands *bands, GuestPagedBand *band) {
    size_t at = home(bands, band->base);
    while (bands->table[at]) at = (at + 1) & (bands->slots - 1);
    bands->table[at] = band;
}

// Room for one more band in the table (at most half full) and the list. 0 or -1.
static int room(GuestPagedBands *bands) {
    if (2 * (bands->count + 1) > bands->slots) {
        size_t slots = bands->slots ? 2 * bands->slots : 16;
        GuestPagedBand **table = calloc(slots, sizeof(*table));
        if (!table) return -1;
        GuestPagedBand **old = bands->table;
        bands->table = table;
        bands->slots = slots;
        for (size_t i = 0; i < bands->count; ++i) place(bands, bands->list[i]);
        free(old);
    }
    if (bands->count == bands->capacity) {
        size_t capacity = bands->capacity ? 2 * bands->capacity : 8;
        GuestPagedBand **list = realloc(bands->list, capacity * sizeof(*list));
        if (!list) return -1;
        bands->list = list;
        bands->capacity = capacity;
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
    bands->list[bands->count++] = band;
    place(bands, band);
    return band;
}

// Takes `band` out of the table: the bands after it in its run move back where their probe allows
// (deletion without tombstones).
static void take_out(GuestPagedBands *bands, const GuestPagedBand *band) {
    size_t mask = bands->slots - 1, hole = home(bands, band->base);
    while (bands->table[hole] != band) hole = (hole + 1) & mask;
    bands->table[hole] = NULL;
    for (size_t at = (hole + 1) & mask; bands->table[at]; at = (at + 1) & mask) {
        size_t want = home(bands, bands->table[at]->base);
        // It may fill the hole when the hole lies between where it wants to be and where it is.
        if (((at - want) & mask) >= ((at - hole) & mask)) {
            bands->table[hole] = bands->table[at];
            bands->table[at] = NULL;
            hole = at;
        }
    }
}

int guest_paged_bands_settle(GuestPagedBands *bands, GuestPagedBand *band) {
    if (!band || !guest_paged_empty(&band->paged)) return 0;
    take_out(bands, band);
    GuestPagedBand *last = bands->list[--bands->count];
    bands->list[band->number] = last;
    last->number = band->number;
    band->base = 0;
    band->next_spare = bands->spare;
    bands->spare = band;
    return 1;
}

GuestPagedBand *guest_paged_bands_at(const GuestPagedBands *bands, size_t number) {
    return number < bands->count ? bands->list[number] : NULL;
}

void guest_paged_bands_clear(GuestPagedBands *bands) {
    for (size_t i = 0; i < bands->count; ++i) {
        guest_paged_clear(&bands->list[i]->paged);
        free(bands->list[i]->tables);
        free(bands->list[i]);
    }
    while (bands->spare) {
        GuestPagedBand *next = bands->spare->next_spare;
        free(bands->spare->tables);
        free(bands->spare);
        bands->spare = next;
    }
    free(bands->list);
    free(bands->table);
    guest_paged_bands_init(bands, bands->host, bands->chunk_shift, bands->band_shift);
}
