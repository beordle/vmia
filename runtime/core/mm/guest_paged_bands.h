#ifndef ELF_RUNTIME_CORE_MM_GUEST_PAGED_BANDS_H
#define ELF_RUNTIME_CORE_MM_GUEST_PAGED_BANDS_H

// The bands of a paged guest address space above its low window (refactor/34-wasm.md, section 4.0):
// a 47-bit address space is too large for one paged window's tables (guest_paged.h), so a host that
// has no MMU (host/nommu/paged_space.h) keeps one window of 2^band_shift bytes, a band, for each
// aligned piece of address space that has something in it, and none for the rest.
//
// A band is made when something in it is first mapped accessible, or holds bytes (an inaccessible
// reservation needs none: host/nommu/paged_space.c), and goes once nothing is mapped in it
// (guest_paged_bands_settle). Finding the band of an address takes the same time however many
// bands there are: a table of them by base, open addressing with linear probing, at most half full.
// A list of them in the order they came also lets the host go through them by number (a band that
// goes takes the last one's number).
//
// A band that goes is kept, its tables zero (guest_paged.h), for the next band to take, until
// guest_paged_bands_clear: what read its tables a moment before (another thread's translated code,
// whose cache of bands, arch/ir/wasm.h IrWasmBand, is refreshed when the mappings change) reads
// zeroes there, and goes the slow way, rather than memory that has become something else.

#include "core/mm/guest_paged.h"

#include <stddef.h>
#include <stdint.h>

typedef struct GuestPagedBand {
    uint64_t base;  // aligned to the band's size; 0 while it is spare
    GuestPaged paged;
    void *tables;   // guest_paged_table_bytes of the band, zero while nothing is mapped
    size_t number;  // its place in GuestPagedBands.list
    struct GuestPagedBand *next_spare;
} GuestPagedBand;

typedef struct {
    const GuestPagedHost *host;
    unsigned chunk_shift, band_shift;
    GuestPagedBand **list; // the bands, by number
    size_t count, capacity;
    GuestPagedBand **table; // by base: NULL where none; `slots` a power of two, or 0
    size_t slots;
    GuestPagedBand *spare; // bands that went, their tables zero
} GuestPagedBands;

// No bands, of 2^band_shift bytes each, of chunks of 2^chunk_shift bytes of `host`'s.
void guest_paged_bands_init(GuestPagedBands *bands, const GuestPagedHost *host, unsigned chunk_shift,
                            unsigned band_shift);
// The band that holds `guest`, or NULL where there is none.
GuestPagedBand *guest_paged_bands_find(const GuestPagedBands *bands, uint64_t guest);
// The band that holds `guest`, made (nothing mapped in it) where there was none: NULL when there is
// no memory for it.
GuestPagedBand *guest_paged_bands_make(GuestPagedBands *bands, uint64_t guest);
// `band` goes where nothing is mapped in it any more (guest_paged_empty). Whether it went.
int guest_paged_bands_settle(GuestPagedBands *bands, GuestPagedBand *band);
// Band number `number` (0 to count - 1), or NULL past the last.
GuestPagedBand *guest_paged_bands_at(const GuestPagedBands *bands, size_t number);
// Unmaps everything in every band, and gives back all their memory, the spare bands' too.
void guest_paged_bands_clear(GuestPagedBands *bands);

#endif
