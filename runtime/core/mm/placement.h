#ifndef VMIA_MM_PLACEMENT_H
#define VMIA_MM_PLACEMENT_H

#include "core/mm/mm.h"

// All intervals are half open. The arena bounds automatic allocation. A
// nonzero hint may have its own window (e.g. above a reserved arena).
typedef struct {
    uint64_t low, high;
} MmInterval;

typedef struct {
    MmInterval arena;
    uint64_t size;       // bytes mapped at base + lead
    uint64_t alignment;  // power of two, at least one guest page
    uint64_t lead;       // page-aligned displacement within the first unit
    uint64_t hint;
    MmInterval hints;    // {0, 0} uses arena
} MmPlacement;

// Under the caller's MM lock. The whole aligned reservation must fit, including
// both margins. Prefer the hole containing the hint, then search top down.
// A null take only queries the layout. Otherwise take commits the visible range
// and must leave it untouched on failure. Only -LINUX_EEXIST allows a retry, and
// -LINUX_ENOMEM at the hint, which then goes where the layout puts it.
// The caller owns region bookkeeping. Returns a guest address or Linux errno.
int64_t mm_allocate(const GuestMemory *memory, MmPlacement request, MmTake take, void *context);

#endif
