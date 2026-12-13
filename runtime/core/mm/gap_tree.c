#include "core/mm/gap_tree.h"
#include "core/instance/record_mm.h"

#include <string.h>

// A fit needs an aligned start, even if the caller asks for an odd size.
// Subtract the leading slop instead of rounding a near-UINT64_MAX address.
static uint64_t capacity(MmInterval gap, uint64_t mask) {
    uint64_t length = gap.high - gap.low, skip = (-gap.low) & mask;
    return skip < length ? length - skip : 0;
}

static void include_child(MmGapNode *root, const MmGapNode *child) {
    if (child->max_page > root->max_page) root->max_page = child->max_page;
    if (child->max_granule > root->max_granule) root->max_granule = child->max_granule;
}

typedef struct {
    uint64_t mask;
    MmCounter *stats;
} GapEdit;

static unsigned height(const MmGapNode *node) { return node ? node->height : 0; }

static MmGapNode *left(MmGapNode *node) { return node->left ? node - node->left : NULL; }
static MmGapNode *right(MmGapNode *node) { return node->right ? node + node->right : NULL; }

// All rewiring goes through here, including both halves of a rotation.
// Child offsets are relative to the parent. An untouched subtree can be
// moved as one sorted run without fixing any of its links.
static MmGapNode *link_node(GapEdit edit, MmGapNode *l, MmGapNode *root, MmGapNode *r) {
    if (edit.stats) ++edit.stats->probes;
    root->left = l ? (uint32_t)(root - l) : 0;
    root->right = r ? (uint32_t)(r - root) : 0;
    root->height = 1 + (height(l) > height(r) ? height(l) : height(r));
    root->max_page = capacity(root->gap, edit.mask);
    root->max_granule = capacity(root->gap, MM_GRANULE - 1);
    if (l) include_child(root, l);
    if (r) include_child(root, r);
    return root;
}

// After descending the taller spine, the changed child grew by at most
// one level. A single or double rotation restores the AVL invariant.
static MmGapNode *balance(GapEdit edit, MmGapNode *l, MmGapNode *root, MmGapNode *r) {
    if (height(l) > height(r) + 1) {
        MmGapNode *a = left(l), *b = right(l);
        if (height(a) >= height(b)) return link_node(edit, a, l, link_node(edit, b, root, r));
        return link_node(edit, link_node(edit, a, l, left(b)), b, link_node(edit, right(b), root, r));
    }
    if (height(r) > height(l) + 1) {
        MmGapNode *a = left(r), *b = right(r);
        if (height(b) >= height(a)) return link_node(edit, link_node(edit, l, root, a), r, b);
        return link_node(edit, link_node(edit, l, root, left(a)), a, link_node(edit, right(a), r, b));
    }
    return link_node(edit, l, root, r);
}

static MmGapNode *join(GapEdit edit, MmGapNode *l, MmGapNode *pivot, MmGapNode *r) {
    if (height(l) > height(r) + 1) {
        MmGapNode *inner = join(edit, right(l), pivot, r);
        return balance(edit, left(l), l, inner);
    }
    if (height(r) > height(l) + 1) {
        MmGapNode *inner = join(edit, l, pivot, left(r));
        return balance(edit, inner, r, right(r));
    }
    return link_node(edit, l, pivot, r);
}

// Walk the OLD tree down to the cut. Only access links in the copy
// when their entire subtree is on the retained side of the cut.
static MmGapNode *prefix(GapEdit edit, const MmGapNode *old, const MmGapNode *cut, MmGapNode *dest_end) {
    if (!old) return NULL;
    if (old >= cut) return prefix(edit, gap_left(old), cut, dest_end);
    MmGapNode *node = dest_end - (cut - old);
    return join(edit, left(node), node, prefix(edit, gap_right(old), cut, dest_end));
}

static MmGapNode *suffix(GapEdit edit, const MmGapNode *old, const MmGapNode *cut, MmGapNode *dest) {
    if (!old) return NULL;
    if (old < cut) return suffix(edit, gap_right(old), cut, dest);
    MmGapNode *node = dest + (old - cut);
    return join(edit, suffix(edit, gap_left(old), cut, dest), node, right(node));
}

static MmGapNode *build(GapEdit edit, MmGapNode *nodes, size_t count) {
    if (!count) return NULL;
    size_t mid = count / 2;
    return link_node(edit, build(edit, nodes, mid), nodes + mid,
                     build(edit, nodes + mid + 1, count - mid - 1));
}


// Emit the complement inside [low, high). Both boundaries lie on granule
// edges or extend into an existing free gap. No shared view outside the
// original granules can reach the edited range.
static size_t emit_gaps(const GuestMemory *memory, MmGapNode *nodes, uint64_t low, uint64_t high) {
    size_t count = 0;
    size_t first = low ? region_lower_bound(memory, low, NULL) : 0;
    for (size_t i = first; i < memory->region_count; ++i) {
        const GuestRegion *region = &memory->regions[i];
        if (region->start.value >= high) break;
        MmInterval used = mm_occupied(region);
        // Visible VMAs are ordered, but a later shared view may extend
        // backwards across several previously emitted gaps. Each gap can
        // be popped only once. Never shorten a preceding shared tail.
        if (used.low < low && (region->permissions & GUEST_SHARED)) {
            while (count && nodes[count - 1].gap.low >= used.low) --count;
            if (count && nodes[count - 1].gap.high > used.low) nodes[count - 1].gap.high = used.low;
        }
        if (low < used.low) nodes[count++].gap = (MmInterval){low, used.low};
        if (used.high > low) low = used.high;
    }
    if (low < high) nodes[count++].gap = (MmInterval){low, high};
    return count;
}

// Include gaps touching either boundary: a newly freed range can join
// both, while a new mapping can cut one gap into two.
static void gap_slice(const MmGapTree *tree, MmInterval *window, size_t *first, size_t *after) {
    size_t lo = 0, hi = tree->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (tree->nodes[mid].gap.high < window->low) lo = mid + 1;
        else hi = mid;
    }
    *first = lo;
    hi = tree->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (tree->nodes[mid].gap.low <= window->high) lo = mid + 1;
        else hi = mid;
    }
    *after = lo;
    if (*first < *after) {
        uint64_t start = tree->nodes[*first].gap.low, end = tree->nodes[*after - 1].gap.high;
        if (start < window->low) window->low = start;
        if (end > window->high) window->high = end;
    }
}

void mm_build_gaps(GuestMemory *memory, const MmGapTree *previous, uint64_t start, uint64_t end,
                   int unchanged) {
    MmGapTree *tree = (void *)(memory->regions + memory->region_count);
    memory->regions_indexed |= REGION_GAP_TREE;
    MmCounter *stats = mm_metrics ? &mm_metrics->work[MM_GAP_UPDATE] : NULL;
    mm_measure(MM_GAP_UPDATE, memory->region_count, 0, 0);
    if (previous && unchanged) {
        memcpy(tree, previous, sizeof(*tree) + previous->count * sizeof(*tree->nodes));
        return;
    }
    MmGapNode *nodes = tree->nodes;
    MmInterval window = {0, UINT64_MAX};
    size_t first = 0, after = 0;
    if (previous) {
        window = mm_granule_interval(start, end);
        gap_slice(previous, &window, &first, &after);
        memcpy(nodes, previous->nodes, first * sizeof(*nodes));
    }
    size_t last = first + emit_gaps(memory, nodes + first, window.low, window.high);
    size_t tail = previous ? previous->count - after : 0;
    if (tail) memcpy(nodes + last, previous->nodes + after, tail * sizeof(*nodes));
    tree->count = last + tail;
    tree->page_size = memory->page_size;
    GapEdit edit = {memory->page_size - 1, stats};
    if (stats && !first && !tail) ++stats->collisions;
    MmGapNode *root = build(edit, nodes + first, last - first);
    // Use the retained neighbour on either side as the joining pivot.
    // The old layout stays read-only until all references are transferred.
    if (first) {
        MmGapNode *pivot = nodes + first - 1;
        MmGapNode *l = prefix(edit, gap_root(previous), previous->nodes + first - 1, pivot);
        root = join(edit, l, pivot, root);
    }
    if (tail) {
        MmGapNode *pivot = nodes + last;
        MmGapNode *r = suffix(edit, gap_root(previous), previous->nodes + after + 1, pivot + 1);
        root = join(edit, root, pivot, r);
    }
    tree->root = root ? (size_t)(root - nodes) : 0;
}
