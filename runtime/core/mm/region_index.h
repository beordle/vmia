#ifndef VMIA_REGION_INDEX_H
#define VMIA_REGION_INDEX_H

#include "core/guest.h"

// The live VMA array is the index. Only a sorted, disjoint, non-wrapping
// array has monotonically increasing ends. For short arrays stay linear.
static inline int region_indexed(const GuestMemory *memory) {
    return memory->regions_indexed && !memory->regions_index_disabled && memory->region_count >= 16;
}

// First region whose exclusive end is above address, or region_count.
// The caller still checks the start for an address falling in a gap.
static inline size_t region_lower_bound(const GuestMemory *memory, uint64_t address, size_t *probes) {
    size_t low = 0, high = memory->region_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const GuestRegion *r = &memory->regions[mid];
        if (probes) ++*probes;
        if (r->start.value + r->size <= address) low = mid + 1;
        else high = mid;
    }
    return low;
}

#endif
