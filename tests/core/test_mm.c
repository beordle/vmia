// Region bookkeeping, free-range search and the memory system calls (core/mm.c).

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

// A host whose mappings exist only in the region list: it records what it was asked to do and
// refuses, as taken by something else, the range starting at `taken`.
static uint64_t taken, maps, moves;

static int fake_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    (void)space, (void)size, (void)access, (void)flags, (void)source, (void)offset;
    ++maps;
    return start == taken ? -LINUX_EEXIST : 0;
}
static int fake_change(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space, (void)start, (void)size;
    return 0;
}
static int fake_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)access;
    return fake_change(space, start, size);
}
static int fake_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    (void)advice;
    return fake_change(space, start, size);
}
static int fake_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    (void)space, (void)old, (void)old_size, (void)to, (void)new_size, (void)flags;
    ++moves;
    return 0;
}
static const MmHost fake_host = {fake_map, fake_change, fake_protect, fake_advise, fake_move};

enum { LOW = 0x100000, HIGH = 0x1000000, PROT_RW = 3, ANONYMOUS_PRIVATE = 0x22, FIXED = 0x10,
       NOREPLACE = 0x100000 };

static void system_calls(void) {
    GuestMemory memory = empty();
    MmSpace space = {.memory = &memory, .low = LOW, .high = HIGH, .host = &fake_host};

    // Without a hint mmap takes the top of the window, and skips a range the host reports taken.
    uint64_t args[6] = {0, 4 * PAGE, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
    CHECK_EQ(mm_map(&space, args, NULL), HIGH - 4 * PAGE);
    taken = HIGH - 8 * PAGE;
    CHECK_EQ(mm_map(&space, args, NULL), HIGH - 12 * PAGE);
    taken = 0;
    // A file mapping needs its file.
    args[3] = 0x02;
    CHECK_EQ(mm_map(&space, args, NULL), -LINUX_EBADF);

    // MAP_FIXED_NOREPLACE refuses a taken range and maps a free one.
    uint64_t fixed[6] = {HIGH - 2 * PAGE, PAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED | NOREPLACE, 0, 0};
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_EEXIST);
    fixed[0] = LOW;
    CHECK_EQ(mm_map(&space, fixed, NULL), LOW);
    fixed[0] = LOW - PAGE;
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_ENOMEM);

    // mremap needs one mapping: three regions after an mprotect, one again after it is undone.
    uint64_t block = HIGH - 4 * PAGE;
    uint64_t grow[6] = {block, 4 * PAGE, 8 * PAGE, 1, 0, 0};
    CHECK_EQ(mm_protect(&space, block + PAGE, PAGE, 1), 0);
    CHECK_EQ(mm_remap(&space, grow), -LINUX_EFAULT);
    CHECK_EQ(mm_protect(&space, block + PAGE, PAGE, PROT_RW), 0);
    uint64_t moved = moves;
    int64_t grown = mm_remap(&space, grow);
    CHECK(grown > 0 && (uint64_t)grown != block);
    CHECK_EQ(moves, moved + 1);
    CHECK_EQ(permissions_at(&memory, (uint64_t)grown + 7 * PAGE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, block), 0);
    // Shrinking only unmaps the end, across mappings too; an unmapped start is EFAULT.
    CHECK_EQ(mm_protect(&space, (uint64_t)grown + PAGE, PAGE, 1), 0);
    uint64_t shrink[6] = {(uint64_t)grown, 8 * PAGE, PAGE, 0, 0, 0};
    CHECK_EQ(mm_remap(&space, shrink), grown);
    CHECK_EQ(permissions_at(&memory, (uint64_t)grown + PAGE), 0);
    shrink[0] = block;
    CHECK_EQ(mm_remap(&space, shrink), -LINUX_EFAULT);
    // MREMAP_DONTUNMAP keeps the old range mapped and needs equal sizes.
    uint64_t keep[6] = {(uint64_t)grown, PAGE, PAGE, 1 | 4, 0, 0};
    int64_t copy = mm_remap(&space, keep);
    CHECK(copy > 0 && copy != grown);
    CHECK_EQ(permissions_at(&memory, (uint64_t)grown), RW | GUEST_ANONYMOUS);
    keep[2] = 2 * PAGE;
    CHECK_EQ(mm_remap(&space, keep), -LINUX_EINVAL);

    // madvise and mprotect refuse holes; unknown advice is EINVAL.
    CHECK_EQ(mm_advise(&space, LOW + PAGE, PAGE, 4), -LINUX_ENOMEM);
    CHECK_EQ(mm_advise(&space, LOW, PAGE, 7), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, LOW, PAGE, 4), 0);
    CHECK_EQ(mm_protect(&space, LOW, 2 * PAGE, 1), -LINUX_ENOMEM);

    // brk grows after `start`, shrinks back, and ignores requests below `start`.
    uint64_t start = 0x200000, brk = start;
    CHECK_EQ(mm_brk(&space, start, &brk, start + PAGE + 1), start + PAGE + 1);
    CHECK_EQ(permissions_at(&memory, start + PAGE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(mm_brk(&space, start, &brk, start - PAGE), start + PAGE + 1);
    CHECK_EQ(mm_brk(&space, start, &brk, start), start);
    CHECK_EQ(permissions_at(&memory, start), 0);
    // It does not grow into another mapping.
    fixed[0] = start + 2 * PAGE;
    fixed[3] = ANONYMOUS_PRIVATE | FIXED;
    CHECK_EQ(mm_map(&space, fixed, NULL), start + 2 * PAGE);
    CHECK_EQ(mm_brk(&space, start, &brk, start + 4 * PAGE), start);
    CHECK_EQ(mm_brk(&space, start, &brk, start + 2 * PAGE), start + 2 * PAGE);

    free(memory.regions);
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

    // Undoing the protection joins the three again, as Linux merges the mappings.
    GuestMemory joined = empty();
    CHECK_EQ(mm_record_map(&joined, 0x10000, 4 * PAGE, RW), 0);
    CHECK_EQ(mm_record_protect(&joined, 0x11000, PAGE, GUEST_READ), 0);
    CHECK_EQ(mm_record_protect(&joined, 0x11000, PAGE, RW), 0);
    CHECK_EQ(joined.region_count, 1);
    CHECK_EQ(mm_record_map(&joined, 0x14000, PAGE, RW), 0);
    CHECK_EQ(joined.region_count, 1);
    CHECK_EQ(mm_record_map(&joined, 0x15000, PAGE, RW | GUEST_ANONYMOUS), 0);
    CHECK_EQ(joined.region_count, 2);
    free(joined.regions);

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
    system_calls();
    return check_result();
}
