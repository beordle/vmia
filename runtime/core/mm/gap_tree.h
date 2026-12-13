#ifndef VMIA_GAP_TREE_H
#define VMIA_GAP_TREE_H

#include "core/mm/placement.h"
#include "core/mm/region_index.h"

// The VMA array is published as a whole. Store its immutable gap tree in
// the same allocation, immediately after the final coalesced region.
// Nodes are in address order. Each nonzero child link is the distance
// in nodes to its parent, so a splice can relocate intact subtrees.
enum { REGION_GAP_TREE = 2, REGION_RECOALESCE = 4 };

typedef struct {
    MmInterval gap;
    uint64_t max_page, max_granule;
    uint32_t left, right, height;
} MmGapNode;

typedef struct {
    size_t count, root;
    uint64_t page_size;
    MmGapNode nodes[];
} MmGapTree;

_Static_assert(sizeof(GuestRegion) % _Alignof(MmGapTree) == 0, "gap tree must stay aligned");

// At most n + 1 gaps, including the ones outside the first and last VMA.
static inline size_t gap_storage(size_t capacity) {
    size_t overhead = sizeof(MmGapTree) + sizeof(MmGapNode);
    size_t stride = sizeof(GuestRegion) + sizeof(MmGapNode);
    if (capacity < REGION_INDEX_MIN || capacity > (SIZE_MAX - overhead) / stride) return 0;
    if (capacity >= UINT32_MAX) return 0;
    return overhead + capacity * stride;
}

static inline const MmGapNode *gap_root(const MmGapTree *tree) {
    return tree->count ? tree->nodes + tree->root : NULL;
}

static inline const MmGapNode *gap_left(const MmGapNode *node) {
    return node->left ? node - node->left : NULL;
}

static inline const MmGapNode *gap_right(const MmGapNode *node) {
    return node->right ? node + node->right : NULL;
}

static inline const MmGapTree *gap_tree(const GuestMemory *memory) {
    if (!(memory->regions_indexed & REGION_GAP_TREE)) return NULL;
    const MmGapTree *tree = (const void *)(memory->regions + memory->region_count);
    return tree->page_size == memory->page_size ? tree : NULL;
}

static inline MmInterval mm_granule_interval(uint64_t start, uint64_t end) {
    uint64_t mask = MM_GRANULE - 1;
    return (MmInterval){start & ~mask, end > UINT64_MAX - mask ? UINT64_MAX : (end + mask) & ~mask};
}

// Shared views reserve both margins of the granule. Keep this calculation
// identical for indexed and unordered layouts, including a saturated end.
static inline MmInterval mm_occupied(const GuestRegion *region) {
    uint64_t start = region->start.value;
    uint64_t end = region->size > UINT64_MAX - start ? UINT64_MAX : start + region->size;
    if (region->permissions & GUEST_SHARED) return mm_granule_interval(start, end);
    return (MmInterval){start, end};
}

void mm_build_gaps(GuestMemory *memory, const MmGapTree *previous, uint64_t start, uint64_t end,
                   int unchanged);

#endif
