#ifndef VMIA_REGION_INDEX_H
#define VMIA_REGION_INDEX_H

#include "core/mm/gap_tree.h"

enum { REGION_INDEX_MIN = 16 };

uint64_t guest_memory_next_gen(void);

// A verified order is useful only while MM owns all subsequent edits.
// A backend that retains writable VMA storage opts out at initialization.
static inline int region_ordered(const GuestMemory *memory) {
    return !memory->regions_index_disabled && memory->regions_indexed;
}

static inline int region_indexed(const GuestMemory *memory) {
    return region_ordered(memory) && (memory->region_root || memory->region_count >= REGION_INDEX_MIN);
}

// First exclusive end above address. A tree descent finds both the
// region and its rank in one pass. A flat verified fallback remains
// searchable even if promotion failed for lack of memory.
static inline const GuestRegion *region_bound(const GuestMemory *memory, uint64_t address,
                                              size_t *index, size_t *probes) {
    size_t low = 0;
    if (memory->region_root) {
        const MmGapNode *node = memory->region_root, *best = NULL;
        while (node) {
            if (probes) ++*probes;
            if (node->region.start.value + node->region.size <= address) {
                low += gap_count(node->left) + 1;
                node = node->right;
            } else {
                best = node;
                node = node->left;
            }
        }
        if (index) *index = low;
        return best ? &best->region : NULL;
    }
    size_t high = memory->region_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const GuestRegion *r = &memory->regions[mid];
        if (probes) ++*probes;
        if (r->start.value + r->size <= address) low = mid + 1;
        else high = mid;
    }
    if (index) *index = low;
    return low < memory->region_count ? &memory->regions[low] : NULL;
}

static inline size_t region_lower_bound(const GuestMemory *memory, uint64_t address, size_t *probes) {
    size_t rank;
    region_bound(memory, address, &rank, probes);
    return rank;
}

#endif
