#include "core/mm/placement.h"
#include "core/instance/record_mm.h"
#include "core/linux_errno.h"

// Shared views reserve complete granules even when the visible region is
// shorter. Derive occupancy from the live region list, including the separate
// stack, so splitting, unmapping and restoring need no second free-space index.
static MmInterval occupied(const GuestRegion *region) {
    uint64_t start = region->start.value;
    uint64_t end = region->size > UINT64_MAX - start ? UINT64_MAX : start + region->size;
    if (region->permissions & GUEST_SHARED) {
        uint64_t mask = MM_GRANULE - 1;
        start &= ~mask;
        end = end > UINT64_MAX - mask ? UINT64_MAX : (end + mask) & ~mask;
    }
    return (MmInterval){start, end};
}

static const GuestRegion *region_at(const GuestMemory *memory, size_t index) {
    return index == memory->region_count ? &memory->stack : &memory->regions[index];
}

// Bound the hole on both sides of the guest page, independent of loader
// insertion order. A collision with an actual mapping discards the hint.
// Alignment may shift the reservation within this hole, never across a VMA.
static uint64_t hinted_base(const GuestMemory *memory, MmInterval hole, uint64_t page,
                            uint64_t span, uint64_t mask) {
    if (!page || page < hole.low || page >= hole.high) return 0;
    MmCounter *stats = mm_metrics ? &mm_metrics->work[MM_HINT] : NULL;
    mm_measure(MM_HINT, memory->region_count, 0, 0);
    for (size_t i = 0; i <= memory->region_count; ++i) {
        const GuestRegion *region = region_at(memory, i);
        if (!region->size) continue;
        if (stats) ++stats->probes;
        MmInterval used = occupied(region);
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

// A collision rules out every fit down to the start of that reservation.
// A reverse pass skips an entire sorted run. Repeat only if we moved since
// loader regions can be unordered and the stack is separate.
static uint64_t highest_base(const GuestMemory *memory, MmInterval arena, uint64_t span, uint64_t mask) {
    if (!span || arena.high < arena.low || span > arena.high - arena.low) return 0;
    MmCounter *stats = mm_metrics ? &mm_metrics->work[MM_SEARCH] : NULL;
    mm_measure(MM_SEARCH, memory->region_count, 0, 0);
    uint64_t base = (arena.high - span) & ~mask;
    while (base >= arena.low) {
        uint64_t before = base;
        for (size_t i = memory->region_count + 1; i; --i) {
            const GuestRegion *region = region_at(memory, i - 1);
            if (!region->size) continue;
            if (stats) ++stats->probes;
            MmInterval used = occupied(region);
            // Earlier entries in a disjoint sorted array can extend only
            // to the end of their last shared granule. The stack is separate.
            if (memory->regions_indexed && i <= memory->region_count &&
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
