#include "core/mm/region_index.h"
#include "core/instance/record_mm.h"
#include "core/linux_errno.h"

// The page and granule maxima are exact for the two normal alignments.
// For a stronger power-of-two alignment they are safe upper bounds. Visit
// higher addresses first and check both arena limits at the chosen gap.
static uint64_t search_gaps(const MmGapNode *root, MmInterval arena,
                            uint64_t span, uint64_t mask, MmCounter *stats) {
    while (root && root->holes) {
        root = root->holes;
        if (stats) ++stats->probes;
        if ((mask >= MM_GRANULE - 1 ? root->max_granule : root->max_page) < span) break;
        MmInterval gap = root->gap;
        if (gap.high <= arena.low) {
            root = root->right;
            continue;
        }
        if (gap.low < arena.high) {
            if (gap.high < arena.high) {
                uint64_t upper = search_gaps(root->right, arena, span, mask, stats);
                if (upper) return upper;
            }
            uint64_t top = gap.high < arena.high ? gap.high : arena.high;
            if (top >= span) {
                uint64_t base = (top - span) & ~mask;
                if (base >= gap.low && base >= arena.low) return base;
            }
            if (stats) ++stats->collisions;
            if (gap.low <= arena.low) break;
        }
        root = root->left;
    }
    return 0;
}

static int hint_gap(const GuestMemory *memory, MmInterval *hole, uint64_t page,
                    uint64_t mask, MmCounter *stats) {
    const MmGapNode *node = memory->region_root, *next = NULL;
    // For a page-aligned request, a hint has to be inside a usable
    // gap. Stronger alignments can skip trailing shared padding and
    // need the actual successor, including VMAs with empty gaps.
    int projected = mask == memory->page_size - 1;
    while (node) {
        if (projected && !(node = node->holes)) break;
        if (stats) ++stats->probes;
        uint64_t end = projected ? node->gap.high : node->region.start.value + node->region.size;
        if (end <= page) node = node->right;
        else {
            next = node;
            node = node->left;
        }
    }
    MmInterval gap = next ? next->gap : (MmInterval){memory->region_tail, UINT64_MAX};
    // No visible mapping may intervene. Only trailing shared padding
    // can be skipped to satisfy a stronger alignment.
    if ((next && next->region.start.value <= page) || page >= gap.high ||
        gap.low >= gap.high || (page < gap.low && mask <= memory->page_size - 1)) return 0;
    if (gap.low > hole->low) hole->low = gap.low;
    if (gap.high < hole->high) hole->high = gap.high;
    return 1;
}

static const GuestRegion *region_at(const GuestMemory *memory, size_t index) {
    return index == memory->region_count ? &memory->stack : guest_region_at(memory, index);
}

// Bound the hole on both sides of the guest page, independent of loader
// insertion order. A collision with an actual mapping discards the hint.
// Alignment may shift the reservation within this hole, never across a VMA.
static uint64_t hinted_base(const GuestMemory *memory, MmInterval hole, uint64_t page,
                            uint64_t span, uint64_t mask) {
    if (!page || page < hole.low || page >= hole.high) return 0;
    MmCounter *stats = mm_metrics ? &mm_metrics->work[MM_HINT] : NULL;
    mm_measure(MM_HINT, memory->region_count, 0, 0);
    const MmGapNode *tree = region_ordered(memory) ? memory->region_root : NULL;
    if (tree && !hint_gap(memory, &hole, page, mask, stats)) {
        if (stats) ++stats->collisions;
        return 0;
    }
    // The stack is mutable independently of the region array.
    for (size_t i = tree ? memory->region_count : 0; i <= memory->region_count; ++i) {
        const GuestRegion *region = region_at(memory, i);
        if (!region->size) continue;
        if (stats) ++stats->probes;
        MmInterval used = mm_occupied(region);
        // Only padding, never a real mapping, may separate a free hint
        // page from the aligned start of its reservation. Page-aligned
        // requests have no latitude to move within an alignment unit.
        if (used.high <= page || (mask > memory->page_size - 1 && region->start.value <= page &&
                                  region->size <= page - region->start.value)) {
            if (used.high > hole.low) hole.low = used.high;
        } else if (used.low > page) {
            if (used.low < hole.high) hole.high = used.low;
        } else {
            if (stats) ++stats->collisions;
            return 0;
        }
    }
    uint64_t base = page & ~mask;
    if (base < hole.low) {
        if (hole.low > UINT64_MAX - mask) return 0;
        base = (hole.low + mask) & ~mask;
    }
    return base <= hole.high && span <= hole.high - base ? base : 0;
}

static uint64_t indexed_base(const GuestMemory *memory, MmInterval arena, uint64_t span,
                             uint64_t mask, MmCounter *stats) {
    uint64_t base = (arena.high - span) & ~mask;
    if (stats) ++stats->probes;
    if (base >= memory->region_tail && base >= arena.low) return base;
    return search_gaps(memory->region_root, arena, span, mask, stats);
}

static uint64_t highest_base(const GuestMemory *memory, MmInterval arena, uint64_t span, uint64_t mask) {
    if (!span || arena.high < arena.low || span > arena.high - arena.low) return 0;
    MmCounter *stats = mm_metrics ? &mm_metrics->work[MM_SEARCH] : NULL;
    mm_measure(MM_SEARCH, memory->region_count, 0, 0);
    const MmGapNode *tree = region_ordered(memory) ? memory->region_root : NULL;
    if (tree) {
        uint64_t base = indexed_base(memory, arena, span, mask, stats);
        if (!base || !memory->stack.size) return base;
        if (stats) ++stats->probes;
        MmInterval stack = mm_occupied(&memory->stack);
        if (stack.low >= base + span || stack.high <= base) return base;
        // No fit above this candidate exists. All lower fits must end
        // before the stack, even when it crosses several gaps.
        if (stats) ++stats->collisions;
        arena.high = stack.low;
        if (arena.high <= arena.low || span > arena.high - arena.low) return 0;
        return indexed_base(memory, arena, span, mask, stats);
    }
    // Unordered loader lists and layouts without an index retain the
    // reverse scan. Every collision lowers the candidate across a reservation.
    uint64_t base = (arena.high - span) & ~mask;
    while (base >= arena.low) {
        uint64_t before = base;
        for (size_t i = memory->region_count + 1; i; --i) {
            const GuestRegion *region = region_at(memory, i - 1);
            if (!region->size) continue;
            if (stats) ++stats->probes;
            MmInterval used = mm_occupied(region);
            // Earlier entries in a disjoint sorted array can extend only
            // to the end of their last shared granule. The stack is separate.
            if (region_ordered(memory) && i <= memory->region_count &&
                used.high <= (base & ~(MM_GRANULE - 1))) break;
            if (used.low >= base + span || used.high <= base) continue;
            if (stats) ++stats->collisions;
            if (used.low < span) return 0;
            base = (used.low - span) & ~mask;
            if (base < arena.low) return 0;
        }
        if (base == before) return base;
    }
    return 0;
}

uint64_t mm_find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size) {
    return highest_base(memory, (MmInterval){low, high}, size, memory->page_size - 1);
}

int64_t mm_allocate(const GuestMemory *memory, MmPlacement request, MmTake take, void *context) {
    uint64_t mask = request.alignment - 1, page_mask = memory->page_size - 1;
    if (!request.alignment || (request.alignment & mask) || mask < page_mask ||
        request.lead > mask || (request.lead & page_mask)) return -LINUX_EINVAL;
    if (!request.size || request.size > UINT64_MAX - request.lead ||
        request.size + request.lead > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t span = (request.size + request.lead + mask) & ~mask;
    MmInterval hints = request.hints.high ? request.hints : request.arena;
    uint64_t hint = hinted_base(memory, hints, request.hint & ~page_mask, span, mask);
    uint64_t base = hint;
    for (;;) {
        if (base) {
            uint64_t address = base + request.lead;
            if (address > INT64_MAX) return -LINUX_ENOMEM;
            int error = take ? take(context, address, request.size) : 0;
            // At the hint the host may also have no memory to give (a host whose guest memory is
            // in bands, host/nommu): the hint is refused, and the layout places the mapping.
            if (error == -LINUX_ENOMEM && base == hint) error = -LINUX_EEXIST;
            if (error != -LINUX_EEXIST) return error ? error : (int64_t)address;
        }
        // The first refusal discards the preference, not the range above
        // it. Subsequent refusals consume one reservation each. Never call
        // take twice on the same base even when the hint is the highest fit.
        do {
            base = highest_base(memory, request.arena, span, mask);
            if (!base) return -LINUX_ENOMEM;
            request.arena.high = base;
        } while (base == hint);
    }
}

int64_t mm_place_with(const GuestMemory *memory, uint64_t hint, uint64_t size, MmTake take, void *context) {
    MmPlacement request = {.arena = {MM_ARENA, MM_ARENA_END}, .size = size, .alignment = MM_GRANULE, .hint = hint};
    return mm_allocate(memory, request, take, context);
}
