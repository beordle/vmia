#ifndef VMIA_GAP_TREE_H
#define VMIA_GAP_TREE_H

#include "core/mm/placement.h"

enum { REGION_RECOALESCE = 4, REGION_REFS_MISSING = 8 };

// Each node owns one VMA and the usable hole immediately before it.
// Subtree cardinality preserves the ordinal API used by the ABI and
// snapshot code. Neighbours allow sequential edits without rank lookups.
typedef struct MmGapNode {
    GuestRegion region;
    struct MmGapNode *left, *right, *prev, *next;
    // Root of the subtree with empty, single-child gap paths bypassed.
    struct MmGapNode *holes;
    size_t count;
    unsigned height;
    MmInterval gap;
    uint64_t max_page, max_granule;
    // Sums over the subtree's VMAs, kept by every link as the counts are: the bytes they span and
    // those of them GUEST_LOCKED, the region list's part of Linux's total_vm and locked_vm
    // (guest_total_vm, guest_locked_vm).
    uint64_t bytes, locked;
} MmGapNode;

static inline size_t gap_count(const MmGapNode *node) { return node ? node->count : 0; }

static inline MmGapNode *gap_at(MmGapNode *node, size_t index) {
    while (node) {
        size_t before = gap_count(node->left);
        if (index == before) return node;
        if (index < before) node = node->left;
        else {
            index -= before + 1;
            node = node->right;
        }
    }
    return NULL;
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

// Borrowed reference summaries follow the same commit as the VMA tree.
MmFile *mm_find_file(const GuestMemory *memory, const uint64_t identity[2], void (*drop)(int64_t));
void mm_edit_refs(GuestMemory *memory, const MmGapNode *removed, const MmGapNode *added);

// Staging allocates before the host callback. Commit is infallible under
// the MM write lock. The detached chain remains valid for reference drops.
MmGapNode *mm_stage_regions(const GuestRegion *items, size_t count);
void mm_free_regions(MmGapNode *first);
// Recomputes the sums of every node of the tree at `root` after its VMAs' permissions were
// changed in place (mlockall's marks), bottom-up; nothing else of the tree changes.
void mm_refresh_sums(MmGapNode *root);
MmGapNode *mm_splice_regions(GuestMemory *memory, size_t first, size_t after,
                             MmGapNode *items, size_t count, MmInterval dirty);

#endif
