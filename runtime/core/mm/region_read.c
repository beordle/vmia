// The region list's readers that core/guest.h declares (guest_region_at, guest_region_next,
// guest_region_from, guest_region_holding, guest_regions_copy): they walk the tree gap_tree.c keeps, and need nothing of its edits, so that
// a reader of guest memory (the shadow engines, their tests) links them without core/mm's allocator.
#include "core/mm/region_index.h"

#include <string.h>

const GuestRegion *guest_tree_region(const GuestMemory *memory, size_t index) {
    return &gap_at(memory->region_root, index)->region;
}

const GuestRegion *guest_region_next(const GuestMemory *memory, const GuestRegion *current) {
    if (memory->region_root) {
        // GuestRegion is the first member of MmGapNode.
        const MmGapNode *node = current ? ((const MmGapNode *)current)->next : gap_at(memory->region_root, 0);
        return node ? &node->region : NULL;
    }
    if (!memory->region_count) return NULL;
    if (!current) return memory->regions;
    return current + 1 == memory->regions + memory->region_count ? NULL : current + 1;
}

const GuestRegion *guest_region_from(const GuestMemory *memory, uint64_t start, int *ordered) {
    *ordered = region_ordered(memory);
    return *ordered ? region_bound(memory, start, NULL, NULL) : guest_region_next(memory, NULL);
}

const GuestRegion *guest_region_holding(const GuestMemory *memory, uint64_t address) {
    int ordered;
    GUEST_REGIONS_OVERLAPPING(memory, p, address, address + 1, ordered) return p;
    return NULL;
}

void guest_regions_copy(const GuestMemory *memory, GuestRegion *out) {
    if (memory->region_root) {
        for (const MmGapNode *p = gap_at(memory->region_root, 0); p; p = p->next) *out++ = p->region;
    } else if (memory->region_count) memcpy(out, memory->regions, memory->region_count * sizeof(*out));
}
