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
// One thread changes the bands at a time (the one that maps or unmaps: the process's memory lock),
// while the process's other threads (vmia-mt.wasm) find them (guest_paged_bands_find,
// guest_paged_bands_at) without a lock, from their way past translated code's tables:
//   - What a reader may hold is never freed before guest_paged_bands_clear (exec, exit): a band,
//     the table and the list it read (a larger one replaces them, and they are kept, retired).
//   - A band that goes closes up the run of the table it was in (no tombstones), which moves the
//     bands after it: a reader that finds nothing while that happened (`changes`, odd meanwhile, a
//     sequence lock) looks again, so that it never misses a band that was there all along.
//   - A band that goes is kept, its tables zero (guest_paged.h), for the next band to take: what
//     read its tables a moment before reads zeroes there, and goes the slow way, until the next band
//     takes it. A thread that reaches the old band's addresses after that, through a cache of bands
//     filled before (translated code's, arch/ir/wasm.h IrWasmBand, refreshed when the mappings
//     change), reaches the new band's memory: only a guest that uses memory while another of its
//     threads unmaps it does, as with the chunks a translated code's TLB keeps.

#include "core/mm/guest_paged.h"

#include <stddef.h>
#include <stdint.h>

typedef struct GuestPagedBand {
    uint64_t base;  // aligned to the band's size
    GuestPaged paged;
    void *tables;   // guest_paged_table_bytes of the band, zero while nothing is mapped
    size_t number;  // its place in the list
    struct GuestPagedBand *next_spare;
} GuestPagedBand;

// The bands by base: NULL where none. `slots` is a power of two.
typedef struct GuestPagedBandTable {
    size_t slots;
    struct GuestPagedBandTable *retired; // the one it replaced, kept until guest_paged_bands_clear
    GuestPagedBand *slot[];
} GuestPagedBandTable;

// The bands by number, `capacity` of them at most.
typedef struct GuestPagedBandList {
    size_t capacity;
    struct GuestPagedBandList *retired;
    GuestPagedBand *band[];
} GuestPagedBandList;

typedef struct {
    const GuestPagedHost *host;
    unsigned chunk_shift, band_shift;
    GuestPagedBandTable *table; // NULL until the first band
    GuestPagedBandList *list;   // NULL until the first band
    size_t count;               // bands in the list
    unsigned changes;           // odd while the table's runs move (above)
    GuestPagedBand *spare;      // bands that went, their tables zero
} GuestPagedBands;

// No bands, of 2^band_shift bytes each, of chunks of 2^chunk_shift bytes of `host`'s.
void guest_paged_bands_init(GuestPagedBands *bands, const GuestPagedHost *host, unsigned chunk_shift,
                            unsigned band_shift);
// The band that holds `guest`, or NULL where there is none. Any thread.
GuestPagedBand *guest_paged_bands_find(const GuestPagedBands *bands, uint64_t guest);
// The band that holds `guest`, made (nothing mapped in it) where there was none: NULL when there is
// no memory for it.
GuestPagedBand *guest_paged_bands_make(GuestPagedBands *bands, uint64_t guest);
// `band` goes where nothing is mapped in it any more (guest_paged_empty). Whether it went.
int guest_paged_bands_settle(GuestPagedBands *bands, GuestPagedBand *band);
// How many bands there are. Any thread.
size_t guest_paged_bands_count(const GuestPagedBands *bands);
// Band number `number` (0 to count - 1), or NULL past the last. Any thread (one that the bands
// change under may see a band twice or miss one that came or went meanwhile).
GuestPagedBand *guest_paged_bands_at(const GuestPagedBands *bands, size_t number);
// Unmaps everything in every band, and gives back all their memory, the spare bands' too: no other
// thread may be looking at them.
void guest_paged_bands_clear(GuestPagedBands *bands);

#endif
