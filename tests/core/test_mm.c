// Region bookkeeping and free-range search (core/mm.c).

#include "check.h"
#include "errno_map.h"
#include "mm.h"

#include <stdlib.h>

enum { PAGE = 4096, RW = GUEST_READ | GUEST_WRITE, RX = GUEST_READ | GUEST_EXEC };

static GuestMemory empty(void) {
    return (GuestMemory){.page_size = PAGE};
}

static unsigned permissions_at(const GuestMemory *memory, uint64_t address) {
    size_t index;
    return mm_find_region(memory, address, &index) ? memory->regions[index].permissions : 0;
}

static uint64_t tracked_bytes(const GuestMemory *memory) {
    uint64_t total = 0;
    for (size_t i = 0; i < memory->region_count; ++i) total += memory->regions[i].size;
    return total;
}

int main(void) {
    GuestMemory memory = empty();

    // A map over a hole adds one region.
    CHECK_EQ(mm_record_map(&memory, 0x10000, 4 * PAGE, RW | GUEST_ANONYMOUS), 0);
    CHECK_EQ(memory.region_count, 1);
    CHECK_EQ(permissions_at(&memory, 0x10000), RW | GUEST_ANONYMOUS);

    // Protecting the middle splits the region in three and keeps the non-access flags.
    CHECK_EQ(mm_record_protect(&memory, 0x11000, PAGE, GUEST_READ), 0);
    CHECK_EQ(memory.region_count, 3);
    CHECK_EQ(permissions_at(&memory, 0x10000), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, 0x11000), GUEST_READ | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, 0x12000), RW | GUEST_ANONYMOUS);
    CHECK_EQ(tracked_bytes(&memory), 4 * PAGE);

    // A map that overlaps existing regions replaces exactly the overlap.
    CHECK_EQ(mm_record_map(&memory, 0x12000, 4 * PAGE, RX), 0);
    CHECK_EQ(permissions_at(&memory, 0x11000), GUEST_READ | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, 0x12000), RX);
    CHECK_EQ(permissions_at(&memory, 0x15000), RX);
    CHECK_EQ(tracked_bytes(&memory), 6 * PAGE);

    // An unmap across several regions removes only the range.
    CHECK_EQ(mm_record_unmap(&memory, 0x11000, 2 * PAGE), 0);
    CHECK_EQ(permissions_at(&memory, 0x10000), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, 0x11000), 0);
    CHECK_EQ(permissions_at(&memory, 0x12000), 0);
    CHECK_EQ(permissions_at(&memory, 0x13000), RX);
    CHECK_EQ(tracked_bytes(&memory), 4 * PAGE);

    // Protecting or unmapping a hole changes nothing.
    CHECK_EQ(mm_record_protect(&memory, 0x40000, PAGE, RW), 0);
    CHECK_EQ(mm_record_unmap(&memory, 0x40000, PAGE), 0);
    CHECK_EQ(tracked_bytes(&memory), 4 * PAGE);

    // Empty and wrapping ranges are rejected.
    CHECK_EQ(mm_record_map(&memory, 0x10000, 0, RW), -LINUX_EINVAL);
    CHECK_EQ(mm_record_unmap(&memory, UINT64_MAX - PAGE + 1, 2 * PAGE), -LINUX_EINVAL);

    // The free-range search returns the highest fit below `high` and skips every mapping,
    // including the stack.
    GuestMemory search = empty();
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0x100000 - 2 * PAGE);
    CHECK_EQ(mm_record_map(&search, 0xf0000, 0x10000, RW), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0xf0000 - 2 * PAGE);
    search.stack = (GuestRegion){{0xe0000}, 0x10000, RW};
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0xe0000 - 2 * PAGE);
    // A gap too small for the request is skipped.
    CHECK_EQ(mm_record_map(&search, 0xd0000, 0xf000, RW), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0xd0000 - 2 * PAGE);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, PAGE), 0xdf000);
    // Nothing fits below `low`.
    CHECK_EQ(mm_find_free(&search, 0xcf000, 0x100000, 2 * PAGE), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x20000, 0x20000), 0);

    free(memory.regions);
    free(search.regions);
    return check_result();
}
