#include "core/mm/region_index.h"
#include "core/instance/record_mm.h"

#include <assert.h>
#include <stdlib.h>

// A fit needs an aligned start, even if the caller asks for an odd size.
// Subtract the leading slop instead of rounding a near-UINT64_MAX address.
static uint64_t capacity(MmInterval gap, uint64_t mask) {
    uint64_t length = gap.high - gap.low, skip = (-gap.low) & mask;
    return skip < length ? length - skip : 0;
}

static void include_child(MmGapNode *root, const MmGapNode *child) {
    if (child->max_page > root->max_page) root->max_page = child->max_page;
    if (child->max_granule > root->max_granule) root->max_granule = child->max_granule;
    root->bytes += child->bytes;
    root->locked += child->locked;
}

// The node's own VMA in its sums, before its children's are added.
static void own_sums(MmGapNode *node) {
    node->bytes = node->region.size;
    node->locked = node->region.permissions & GUEST_LOCKED ? node->region.size : 0;
}

void mm_refresh_sums(MmGapNode *node) {
    if (!node) return;
    mm_refresh_sums(node->left);
    mm_refresh_sums(node->right);
    own_sums(node);
    // The maxima include the children's already: taking them again leaves them as they are.
    if (node->left) include_child(node, node->left);
    if (node->right) include_child(node, node->right);
}

typedef struct {
    uint64_t mask;
    MmCounter *stats;
} GapEdit;

static unsigned height(const MmGapNode *node) { return node ? node->height : 0; }

static MmGapNode *link_node(GapEdit edit, MmGapNode *l, MmGapNode *root, MmGapNode *r) {
    if (edit.stats) ++edit.stats->probes;
    // Project the AVL onto nonempty gaps. Keep empty separators only
    // where two live branches meet. A contiguous run costs no descent.
    MmGapNode *a = l ? l->holes : NULL, *b = r ? r->holes : NULL;
    root->holes = root->gap.low < root->gap.high || (a && b) ? root : (a ? a : b);
    root->left = l;
    root->right = r;
    root->count = gap_count(l) + gap_count(r) + 1;
    root->height = 1 + (height(l) > height(r) ? height(l) : height(r));
    root->max_page = capacity(root->gap, edit.mask);
    root->max_granule = capacity(root->gap, MM_GRANULE - 1);
    own_sums(root);
    if (l) include_child(root, l);
    if (r) include_child(root, r);
    return root;
}

// After descending the taller spine, the changed child grew by at most
// one level. A single or double rotation restores the AVL invariant.
static MmGapNode *balance(GapEdit edit, MmGapNode *l, MmGapNode *root, MmGapNode *r) {
    if (height(l) > height(r) + 1) {
        MmGapNode *a = l->left, *b = l->right;
        if (height(a) >= height(b)) return link_node(edit, a, l, link_node(edit, b, root, r));
        return link_node(edit, link_node(edit, a, l, b->left), b, link_node(edit, b->right, root, r));
    }
    if (height(r) > height(l) + 1) {
        MmGapNode *a = r->left, *b = r->right;
        if (height(b) >= height(a)) return link_node(edit, link_node(edit, l, root, a), r, b);
        return link_node(edit, link_node(edit, l, root, a->left), a, link_node(edit, a->right, r, b));
    }
    return link_node(edit, l, root, r);
}

static MmGapNode *join(GapEdit edit, MmGapNode *l, MmGapNode *pivot, MmGapNode *r) {
    if (height(l) > height(r) + 1) {
        assert(l); // taller than another tree: not empty
        MmGapNode *inner = join(edit, l->right, pivot, r);
        return balance(edit, l->left, l, inner);
    }
    if (height(r) > height(l) + 1) {
        assert(r);
        MmGapNode *inner = join(edit, l, pivot, r->left);
        return balance(edit, inner, r, r->right);
    }
    return link_node(edit, l, pivot, r);
}

// Split by rank. Only spine links change. In-order neighbour links are
// repaired once at the two splice boundaries, never during rotations.
typedef struct { MmGapNode *before, *after; } Split;

static Split split(GapEdit edit, MmGapNode *root, size_t rank) {
    if (!rank) return (Split){NULL, root};
    if (rank == gap_count(root)) return (Split){root, NULL};
    assert(root); // 0 < rank < gap_count(root)
    size_t left = gap_count(root->left);
    if (rank <= left) {
        Split cut = split(edit, root->left, rank);
        cut.after = join(edit, cut.after, root, root->right);
        return cut;
    }
    Split cut = split(edit, root->right, rank - left - 1);
    cut.before = join(edit, root->left, root, cut.before);
    return cut;
}

static MmGapNode *concat(GapEdit edit, MmGapNode *left, MmGapNode *right) {
    if (!left || !right) return left ? left : right;
    Split pivot = split(edit, right, 1);
    return join(edit, left, pivot.before, pivot.after);
}

static MmGapNode *build(GapEdit edit, MmGapNode **cursor, size_t count) {
    if (!count) return NULL;
    MmGapNode *left = build(edit, cursor, count / 2);
    MmGapNode *root = *cursor;
    *cursor = root->next;
    return link_node(edit, left, root, build(edit, cursor, count - count / 2 - 1));
}

// The visible gap can be covered at either end by a shared VMA several
// neighbours away. Only views touching the two boundary granules matter.
// A null successor represents the free tail above the last VMA.
static MmInterval gap_before(const MmGapNode *prev, const MmGapNode *next) {
    uint64_t low = prev ? prev->region.start.value + prev->region.size : 0;
    uint64_t high = next ? next->region.start.value : UINT64_MAX;
    if (low == high) return (MmInterval){low, high};
    uint64_t mask = MM_GRANULE - 1;
    if (low & mask) {
        uint64_t edge = low & ~mask;
        for (const MmGapNode *p = prev; p && p->region.start.value + p->region.size > edge; p = p->prev) {
            if (p->region.permissions & GUEST_SHARED) {
                low = mm_occupied(&p->region).high;
                break;
            }
        }
    }
    if (next && (high & mask)) {
        uint64_t edge = high & ~mask;
        for (const MmGapNode *p = next; p && (p->region.start.value & ~mask) == edge; p = p->next) {
            if (p->region.permissions & GUEST_SHARED) {
                high = edge;
                break;
            }
        }
    }
    if (low >= high) low = high = next ? next->region.start.value : UINT64_MAX;
    return (MmInterval){low, high};
}

// Recompute the intersecting gaps and their ancestors bottom-up. Empty
// gaps use the visible start so search order is preserved through padding.
static void refresh(GapEdit edit, MmGapNode *node, size_t begin, size_t end) {
    if (!node || begin >= end) return;
    size_t rank = gap_count(node->left);
    if (begin < rank) refresh(edit, node->left, begin, end < rank ? end : rank);
    if (begin <= rank && rank < end) node->gap = gap_before(node->prev, node);
    if (end > rank + 1) refresh(edit, node->right, begin > rank ? begin - rank - 1 : 0, end - rank - 1);
    link_node(edit, node->left, node, node->right);
}

void mm_free_regions(MmGapNode *node) {
    while (node) {
        MmGapNode *next = node->next;
        free(node);
        node = next;
    }
}

MmGapNode *mm_stage_regions(const GuestRegion *items, size_t count) {
    MmGapNode *head = NULL, *last = NULL;
    for (size_t i = 0; i < count; ++i) {
        MmGapNode *node = malloc(sizeof(*node));
        if (!node) {
            mm_free_regions(head);
            return NULL;
        }
        *node = (MmGapNode){.region = items[i], .prev = last};
        if (last) last->next = node;
        else head = node;
        last = node;
    }
    return head;
}

static void connect(MmGapNode *l, MmGapNode *r) {
    if (l) l->next = r;
    if (r) r->prev = l;
}

// A generation (GuestMemory.region_gen) no layout of the process had before. One counter for all of
// them: an address space made anew where another was starts again from an empty GuestMemory, and a
// count of its own would come to the values that threads still keep pointers for (guest_memory.c).
static uint64_t next_generation(void) {
    static _Atomic uint64_t last;
    return atomic_fetch_add_explicit(&last, 1, memory_order_relaxed) + 1;
}

MmGapNode *mm_splice_regions(GuestMemory *memory, size_t first, size_t after,
                             MmGapNode *items, size_t count, MmInterval dirty) {
    GapEdit edit = {memory->page_size - 1, mm_metrics ? &mm_metrics->work[MM_GAP_UPDATE] : NULL};
    MmGapNode *old = memory->region_root;
    Split prefix = split(edit, old, first);
    Split suffix = split(edit, prefix.after, after - first);
    MmGapNode *removed = gap_at(suffix.before, 0);
    if (removed) {
        removed->prev = NULL;
        gap_at(suffix.before, after - first - 1)->next = NULL;
    }
    mm_edit_refs(memory, removed, items);
    MmGapNode *l = first ? gap_at(prefix.before, first - 1) : NULL;
    MmGapNode *r = gap_at(suffix.after, 0);
    MmGapNode *cursor = items, *middle = build(edit, &cursor, count);
    if (middle) {
        connect(l, items);
        connect(gap_at(middle, count - 1), r);
    } else connect(l, r);
    memory->region_root = concat(edit, concat(edit, prefix.before, middle), suffix.after);
    memory->region_count = gap_count(memory->region_root);
    memory->region_gen = next_generation();
    memory->regions = NULL;
    memory->regions_indexed = 1 | (memory->regions_indexed & REGION_REFS_MISSING);
    if (!memory->region_root) memory->regions_indexed = 1;
    mm_measure(MM_GAP_UPDATE, memory->region_count, 0, !l && !r);
    size_t begin = first, end = first + count + (r != NULL);
    if (dirty.low < dirty.high) {
        size_t a = region_lower_bound(memory, dirty.low, NULL);
        size_t b = region_lower_bound(memory, dirty.high, NULL);
        if (a < begin) begin = a;
        if (b < memory->region_count) ++b;
        if (b > end) end = b;
    }
    refresh(edit, memory->region_root, begin, end);
    if (end == memory->region_count) {
        MmGapNode *last = end ? gap_at(memory->region_root, end - 1) : NULL;
        memory->region_tail = gap_before(last, NULL).low;
    }
    return removed;
}

void guest_regions_dispose(GuestMemory *memory) {
    mm_free_regions(gap_at(memory->region_root, 0));
    free(memory->regions);
    memory->regions = NULL;
    memory->region_count = 0;
    memory->regions_indexed = 0;
    free(memory->region_refs);
    memory->region_refs = NULL;
    memory->region_root = NULL;
    memory->region_tail = 0;
    memory->region_gen = next_generation();
}

GuestRegion *guest_regions_reserve(GuestMemory *memory, size_t capacity) {
    if (capacity < memory->region_count || capacity > SIZE_MAX / sizeof(GuestRegion)) return NULL;
    GuestRegion *regions = realloc(memory->regions, (capacity ? capacity : 1) * sizeof(*regions));
    if (!regions) return NULL;
    if (memory->region_root) {
        guest_regions_copy(memory, regions);
        mm_free_regions(gap_at(memory->region_root, 0));
    }
    free(memory->region_refs);
    memory->region_refs = NULL;
    memory->region_root = NULL;
    memory->region_tail = 0;
    memory->region_gen = next_generation();
    memory->regions_indexed = 0;
    memory->regions = regions;
    return regions;
}
