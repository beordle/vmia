// The region list's readers that core/guest.h declares (guest_region_at, guest_region_next,
// guest_region_overlapping, guest_region_find, guest_regions_copy, guest_total_vm, guest_locked_vm): they walk the tree gap_tree.c keeps, and need nothing of its edits, so that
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

void guest_regions_copy(const GuestMemory *memory, GuestRegion *out) {
    if (memory->region_root) {
        for (const MmGapNode *p = gap_at(memory->region_root, 0); p; p = p->next) *out++ = p->region;
    } else if (memory->region_count) memcpy(out, memory->regions, memory->region_count * sizeof(*out));
}

const GuestRegion *guest_region_overlapping(const GuestMemory *memory, uint64_t start, uint64_t end,
                                            const GuestRegion *current) {
    if (start >= end) return NULL;
    if (region_ordered(memory)) {
        // The first region whose end lies above `start`; after it, the list in order until one
        // starts at or past `end`.
        const GuestRegion *r = current ? guest_region_next(memory, current) : region_bound(memory, start, NULL, NULL);
        return r && r->start.value < end ? r : NULL;
    }
    for (const GuestRegion *r = guest_region_next(memory, current); r; r = guest_region_next(memory, r))
        if (r->start.value < end && r->start.value + r->size > start) return r;
    return NULL;
}

const GuestRegion *guest_region_find(const GuestMemory *memory, uint64_t address) {
    const GuestRegion *r = guest_region_overlapping(memory, address, address == UINT64_MAX ? address : address + 1, NULL);
    return r && address - r->start.value < r->size ? r : NULL;
}
static uint64_t mapped(const GuestMemory *memory, unsigned locked) {
    const GuestRegion *stack = &memory->stack;
    uint64_t bytes = !locked || (stack->permissions & GUEST_LOCKED) ? stack->size : 0;
    if (memory->region_root) return bytes + (locked ? memory->region_root->locked : memory->region_root->bytes);
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = &memory->regions[i];
        if (!locked || (r->permissions & GUEST_LOCKED)) bytes += r->size;
    }
    return bytes;
}

uint64_t guest_total_vm(const GuestMemory *memory) { return mapped(memory, 0); }
uint64_t guest_locked_vm(const GuestMemory *memory) { return mapped(memory, 1); }
