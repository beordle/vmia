// Region bookkeeping, free-range search, the memory system calls and the guest address layout
// (core/mm/mm.c), with x86-64's 4 KiB pages and with aarch64's 16 KiB guest pages on a host with
// smaller ones.

#include "check.h"
#include "linux_errno.h"
#include "core/mm/mm.h"
#include "core/mm/placement.h"
#include "core/mm/gap_tree.h"
#include "core/instance/record_mm.h"
#include "abi/guest_abi.h"

#include <stdlib.h>
#include <string.h>

enum { PAGE = 4096, RW = GUEST_READ | GUEST_WRITE, RX = GUEST_READ | GUEST_EXEC };

static GuestMemory empty(void) {
    return (GuestMemory){.page_size = PAGE};
}

static unsigned permissions_at(const GuestMemory *memory, uint64_t address) {
    size_t index;
    return mm_find_region(memory, address, &index) ? guest_region_at(memory, index)->permissions : 0;
}

static uint64_t tracked_bytes(const GuestMemory *memory) {
    uint64_t total = 0;
    for (size_t i = 0; i < memory->region_count; ++i) total += guest_region_at(memory, i)->size;
    return total;
}

// A host whose mappings exist only in the region list: it records what it was asked to do and
// refuses, as taken by something else, the range starting at `taken`. It counts the ranges it is
// given that are not whole guest pages: core/mm/mm.h promises none.
static uint64_t taken, maps, moves, unaligned;

static void check_pages(const MmSpace *space, uint64_t start, uint64_t size) {
    uint64_t mask = space->memory->page_size - 1;
    if ((start & mask) || (size & mask) || !size) ++unaligned;
}

static int fake_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    (void)access, (void)flags, (void)source, (void)offset;
    check_pages(space, start, size);
    ++maps;
    return start == taken ? -LINUX_EEXIST : 0;
}
static int fake_change(const MmSpace *space, uint64_t start, uint64_t size) {
    check_pages(space, start, size);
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
    (void)flags;
    check_pages(space, old, old_size);
    check_pages(space, to, new_size);
    ++moves;
    return 0;
}
static uint64_t synced; // the bytes fake_sync was given
static int fake_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    (void)flags;
    synced += size;
    return fake_change(space, start, size);
}
static const MmHost fake_host = {.map = fake_map, .unmap = fake_change, .protect = fake_protect, .advise = fake_advise,
                                 .move = fake_move, .sync = fake_sync};
// A host that cannot move mappings (Windows).
static const MmHost copying_host = {.map = fake_map, .unmap = fake_change, .protect = fake_protect,
                                    .advise = fake_advise, .sync = fake_sync};

static int fake_take(void *context, uint64_t start, uint64_t size) {
    (void)context, (void)size;
    return start == taken ? -LINUX_EEXIST : 0;
}

enum { PROT_RW = 3, ANONYMOUS_PRIVATE = 0x22, ANONYMOUS_SHARED = 0x21, FIXED = 0x10, NOREPLACE = 0x100000,
       MAP_32BIT = 0x40 };

// A window at the top of the arena, where mmap places memory.
static const uint64_t LOW = MM_ARENA_END - 0xf00000, HIGH = MM_ARENA_END;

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
    memory.stack = (GuestRegion){.start = {LOW + 16 * PAGE}, .size = 4 * PAGE, .permissions = RW};
    fixed[0] = LOW + 15 * PAGE;
    fixed[1] = 2 * PAGE;
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_EEXIST);
    fixed[3] &= ~(uint64_t)NOREPLACE;
    CHECK_EQ(mm_map(&space, fixed, NULL), (int64_t)(LOW + 15 * PAGE));
    CHECK_EQ(memory.stack.size, 0u);
    CHECK_EQ(mm_unmap(&space, LOW + 15 * PAGE, 5 * PAGE), 0);
    memory.stack = (GuestRegion){0};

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

    // Fork advice is kept in the regions (a host that forks by copying honors it), split where it
    // starts and ends, through mprotect, and undone by its opposite. MADV_WIPEONFORK takes private
    // anonymous memory only.
    enum { DONTFORK = 10, DOFORK = 11, WIPEONFORK = 18, KEEPONFORK = 19 };
    uint64_t advised = HIGH - 12 * PAGE;
    CHECK_EQ(mm_advise(&space, advised + PAGE, PAGE, WIPEONFORK), 0);
    CHECK_EQ(permissions_at(&memory, advised), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, advised + PAGE), RW | GUEST_ANONYMOUS | GUEST_WIPEONFORK);
    CHECK_EQ(permissions_at(&memory, advised + 2 * PAGE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(mm_advise(&space, advised, 2 * PAGE, DONTFORK), 0);
    CHECK_EQ(permissions_at(&memory, advised), RW | GUEST_ANONYMOUS | GUEST_DONTFORK);
    CHECK_EQ(mm_protect(&space, advised + PAGE, PAGE, 1), 0);
    CHECK_EQ(permissions_at(&memory, advised + PAGE), GUEST_READ | GUEST_ANONYMOUS | GUEST_WIPEONFORK | GUEST_DONTFORK);
    CHECK_EQ(mm_protect(&space, advised + PAGE, PAGE, PROT_RW), 0);
    CHECK_EQ(mm_advise(&space, advised, 2 * PAGE, DOFORK), 0);
    CHECK_EQ(mm_advise(&space, advised, 2 * PAGE, KEEPONFORK), 0);
    CHECK_EQ(permissions_at(&memory, advised + PAGE), RW | GUEST_ANONYMOUS);
    size_t whole = 0;
    CHECK(mm_find_region(&memory, advised, &whole) && guest_region_at(&memory, whole)->size >= 4 * PAGE);
    uint64_t shared_args[6] = {0, PAGE, PROT_RW, ANONYMOUS_SHARED, 0, 0};
    int64_t shared_anonymous = mm_map(&space, shared_args, NULL);
    CHECK(shared_anonymous > 0);
    CHECK_EQ(mm_advise(&space, (uint64_t)shared_anonymous, PAGE, WIPEONFORK), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, (uint64_t)shared_anonymous, PAGE, DONTFORK), 0);
    CHECK_EQ(mm_unmap(&space, (uint64_t)shared_anonymous, PAGE), 0);

    // brk grows after `start`, shrinks back, and ignores requests below `start`.
    uint64_t start = LOW + 0x100000, brk = start;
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

    // msync checks its flags, its start and that the range is mapped, and gives the host only
    // the shared file mappings in it.
    CHECK_EQ(mm_sync(&space, LOW, PAGE, 1 | 4), -LINUX_EINVAL);
    CHECK_EQ(mm_sync(&space, LOW, PAGE, 8), -LINUX_EINVAL);
    CHECK_EQ(mm_sync(&space, LOW + 1, PAGE, 4), -LINUX_EINVAL);
    CHECK_EQ(mm_sync(&space, LOW + PAGE, PAGE, 4), -LINUX_ENOMEM);
    CHECK_EQ(mm_sync(&space, LOW, 0, 4), 0);
    MmSource source = {.host_file = 3};
    uint64_t file[6] = {0, 2 * PAGE, PROT_RW, 0x01, 3, 0};
    int64_t shared = mm_map(&space, file, &source);
    CHECK(shared > 0);
    synced = 0;
    CHECK_EQ(mm_sync(&space, LOW, PAGE, 4), 0);
    CHECK_EQ(synced, 0);
    CHECK_EQ(mm_sync(&space, (uint64_t)shared, 2 * PAGE - 1, 4), 0);
    CHECK_EQ(synced, 2 * PAGE);

    // A host that cannot move mappings cannot grow or move a shared one; it can shrink it.
    MmSpace copying = space;
    copying.host = &copying_host;
    uint64_t grow_shared[6] = {(uint64_t)shared, 2 * PAGE, 4 * PAGE, 1, 0, 0};
    CHECK_EQ(mm_remap(&copying, grow_shared), -LINUX_ENOMEM);
    grow_shared[2] = PAGE;
    CHECK_EQ(mm_remap(&copying, grow_shared), shared);

    // Immutable image bytes can back a shared read-only view or a writable
    // private copy. A later protection change cannot upgrade the shared view.
    MmSource image = {.host_file = -1, .contents = "ELF", .length = 3};
    uint64_t view[6] = {0, PAGE, PROT_RW, 1, 3, 0};
    CHECK_EQ(mm_map(&space, view, &image), -LINUX_EACCES);
    view[2] = 1;
    int64_t address = mm_map(&space, view, &image);
    CHECK(address > 0);
    CHECK_EQ(permissions_at(&memory, (uint64_t)address), GUEST_READ | GUEST_SHARED | GUEST_SHARED_NO_WRITE | GUEST_IMAGE_COPY);
    CHECK_EQ(mm_protect(&space, (uint64_t)address, PAGE, PROT_RW), -LINUX_EACCES);
    CHECK_EQ(mm_unmap(&space, (uint64_t)address, PAGE), 0);
    view[2] = PROT_RW;
    view[3] = 2;
    CHECK(mm_map(&space, view, &image) > 0);

    guest_regions_dispose(&memory);
}

// The layout two workers give the same loader and system calls: one whose window is the arena
// (Windows) and one whose window reaches below it (Linux). Both must place everything at the same
// addresses, so that a snapshot of either restores on the other.
// A window that the host shares below the arena and above it (MmSpace.shared_high, shared_low), as
// the Windows worker's does: the host's own memory there is never replaced or unmapped, a MAP_FIXED
// over it fails with ENOMEM, and a hint is taken where it is free.
static const uint64_t HOST_BELOW = MM_ARENA - 0x100000, HOST_ABOVE = MM_ARENA_END + 0x100000, HOST_BYTES = 0x10000;
static uint64_t trespasses; // host calls that would have replaced or unmapped the host's memory

static int host_owns(uint64_t start, uint64_t size) {
    return (start < HOST_BELOW + HOST_BYTES && start + size > HOST_BELOW) ||
           (start < HOST_ABOVE + HOST_BYTES && start + size > HOST_ABOVE);
}
static int sharing_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                       const MmSource *source, uint64_t offset) {
    (void)space, (void)access, (void)source, (void)offset;
    if (!host_owns(start, size)) return 0;
    if (flags & MM_REPLACE) ++trespasses;
    return -LINUX_EEXIST;
}
static int sharing_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    if (host_owns(start, size)) ++trespasses;
    return 0;
}
static int sharing_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                        unsigned flags) {
    (void)space, (void)old, (void)old_size;
    if ((flags & MM_REPLACE) && host_owns(to, new_size)) ++trespasses;
    return 0;
}
static const MmHost sharing_host = {.map = sharing_map, .unmap = sharing_unmap, .protect = fake_protect,
                                    .advise = fake_advise, .move = sharing_move, .sync = fake_sync};

static void shared_window(void) {
    GuestMemory memory = empty();
    MmSpace space = {.memory = &memory, .low = 0x10000, .high = UINT64_C(0x7ffffffff000), .shared_high = MM_ARENA,
                     .shared_low = MM_ARENA_END, .host = &sharing_host};
    uint64_t fixed[6] = {HOST_BELOW - PAGE, 2 * PAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED, 0, 0};
    // Below the arena: MAP_FIXED where the host has nothing maps; over the host's memory, ENOMEM.
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_ENOMEM);
    fixed[0] = HOST_BELOW - 2 * PAGE;
    CHECK_EQ(mm_map(&space, fixed, NULL), HOST_BELOW - 2 * PAGE);
    fixed[0] = HOST_BELOW - 2 * PAGE, fixed[1] = 3 * PAGE; // over its own mapping and the host's
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_ENOMEM);
    CHECK_EQ(permissions_at(&memory, HOST_BELOW - PAGE), RW | GUEST_ANONYMOUS);
    // munmap across both takes the guest's mapping and leaves the host's memory alone.
    CHECK_EQ(mm_unmap(&space, HOST_BELOW - 2 * PAGE, 4 * PAGE), 0);
    CHECK_EQ(memory.region_count, 0);
    // Above the arena the same, and MAP_FIXED_NOREPLACE over the host's memory is EEXIST.
    fixed[0] = HOST_ABOVE, fixed[1] = PAGE;
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_ENOMEM);
    fixed[3] = ANONYMOUS_PRIVATE | NOREPLACE;
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_EEXIST);
    // A hint is taken where it is free, above the arena and below it; over the host's memory the
    // mapping goes where the layout puts it.
    uint64_t hinted[6] = {HOST_ABOVE + HOST_BYTES, PAGE, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
    CHECK_EQ(mm_map(&space, hinted, NULL), HOST_ABOVE + HOST_BYTES);
    hinted[0] = HOST_ABOVE;
    int64_t placed = mm_map(&space, hinted, NULL);
    CHECK(placed >= (int64_t)MM_ARENA && placed < (int64_t)MM_ARENA_END);
    hinted[0] = HOST_BELOW - 0x100000;
    CHECK_EQ(mm_map(&space, hinted, NULL), HOST_BELOW - 0x100000);
    CHECK_EQ(mm_unmap(&space, HOST_BELOW - 0x100000, PAGE), 0);
    hinted[0] = HOST_BELOW;
    placed = mm_map(&space, hinted, NULL);
    CHECK(placed >= (int64_t)MM_ARENA && placed < (int64_t)MM_ARENA_END);
    // mremap may not move a mapping onto the host's memory.
    uint64_t moved[6] = {(uint64_t)placed, PAGE, PAGE, 3, HOST_BELOW, 0}; // MREMAP_MAYMOVE | MREMAP_FIXED
    CHECK_EQ(mm_remap(&space, moved), -LINUX_ENOMEM);
    CHECK_EQ(permissions_at(&memory, (uint64_t)placed), RW | GUEST_ANONYMOUS);
    CHECK_EQ(trespasses, 0);
    guest_regions_dispose(&memory);
}

static void layout(void) {
    const uint64_t granule = MM_GRANULE, stack_bytes = MM_STACK_BYTES;
    GuestMemory arena_memory = empty(), wide_memory = empty();
    MmSpace arena = {.memory = &arena_memory, .low = MM_ARENA, .high = MM_ARENA_END,
                     .map_32bit_limit = 0x80000000, .host = &fake_host};
    MmSpace wide = {.memory = &wide_memory, .low = 0x10000, .high = MM_ARENA_END,
                    .map_32bit_limit = 0x80000000, .host = &fake_host};
    MmSpace *spaces[] = {&arena, &wide};
    for (size_t i = 0; i < 2; ++i) {
        const MmSpace *space = spaces[i];
        // The stack first, at the top; the program at MM_ARENA_PROGRAMS; the interpreter and the
        // vDSO top-down below the stack, each starting on a granule.
        CHECK_EQ(mm_place(space, 0, stack_bytes, RW, 0), MM_ARENA_END - stack_bytes);
        CHECK_EQ(mm_place(space, MM_ARENA_PROGRAMS, 0x23000, RX, 0), MM_ARENA_PROGRAMS);
        uint64_t interpreter = MM_ARENA_END - stack_bytes - 0x30000;
        CHECK_EQ(mm_place(space, 0, 0x2d000, RX, 0), interpreter);
        CHECK_EQ(mm_place(space, 0, PAGE, RX, 0), interpreter - granule);
        // A taken program address moves the program top-down too.
        CHECK_EQ(mm_place(space, MM_ARENA_PROGRAMS, PAGE, RX, 0), interpreter - 2 * granule);

        // mmap fills the arena top-down below the stack, a page at a time, first in the rest of
        // the interpreter's last granule.
        uint64_t below_stack = MM_ARENA_END - stack_bytes;
        uint64_t args[6] = {0, PAGE, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
        CHECK_EQ(mm_map(space, args, NULL), below_stack - PAGE);
        // A hint is taken where it is free (below the arena too: where the windows differ, below).
        args[0] = MM_ARENA + 0x100000;
        CHECK_EQ(mm_map(space, args, NULL), MM_ARENA + 0x100000);
        args[0] = 0;
        CHECK_EQ(mm_map(space, args, NULL), below_stack - 2 * PAGE);

        // A shared mapping the kernel places starts on a granule and keeps the rest of it free:
        // a private one placed after it, by hint or not, goes elsewhere.
        uint64_t shared[6] = {0, PAGE, PROT_RW, ANONYMOUS_SHARED, 0, 0};
        uint64_t shared_at = interpreter - 3 * granule;
        CHECK_EQ(mm_map(space, shared, NULL), shared_at);
        CHECK_EQ(permissions_at(space->memory, shared_at), RW | GUEST_ANONYMOUS | GUEST_SHARED);
        args[0] = shared_at + PAGE;
        CHECK_EQ(mm_map(space, args, NULL), below_stack - 3 * PAGE);
        // Its hint is rounded down to a granule; a MAP_FIXED shared mapping keeps its address.
        shared[0] = MM_ARENA + 0x200000 + PAGE;
        CHECK_EQ(mm_map(space, shared, NULL), MM_ARENA + 0x200000);
        shared[0] = MM_ARENA + 0x300000 + PAGE;
        shared[3] = ANONYMOUS_SHARED | FIXED;
        CHECK_EQ(mm_map(space, shared, NULL), MM_ARENA + 0x300000 + PAGE);
        // An unmapped shared granule is free again.
        CHECK_EQ(mm_unmap(space, shared_at, PAGE), 0);
        args[0] = shared_at;
        CHECK_EQ(mm_map(space, args, NULL), shared_at);

        // A shared file mapping starts as far into its granule as its offset is into one, and
        // the granules it touches stay its own: the first, before it, too.
        MmSource source = {.host_file = 3};
        uint64_t file[6] = {0, 3 * PAGE, PROT_RW, 0x01, 3, 0x29000};
        uint64_t file_granule = interpreter - 4 * granule;
        CHECK_EQ(mm_map(space, file, &source), file_granule + 0x9000);
        args[0] = file_granule;
        CHECK_EQ(mm_map(space, args, NULL), interpreter - PAGE);
        // Its hint keeps the offset's place too.
        file[0] = MM_ARENA + 0x400000;
        CHECK_EQ(mm_map(space, file, &source), MM_ARENA + 0x409000);

        // A busy prefix need not push a free shared hint to the top of the arena.
        // The adjacent granule must still have room for both lead and length.
        uint64_t prefix = MM_ARENA + 0x500000;
        args[0] = prefix;
        CHECK_EQ(mm_map(space, args, NULL), prefix);
        file[0] = prefix + PAGE;
        CHECK_EQ(mm_map(space, file, &source), prefix + granule + 0x9000);
        file[1] = granule;
        args[0] = prefix + 3 * granule;
        CHECK_EQ(mm_map(space, args, NULL), args[0]);
        file[0] = prefix + granule + PAGE;
        CHECK(mm_map(space, file, &source) > (int64_t)args[0]);
        CHECK_EQ(permissions_at(space->memory, args[0]), RW | GUEST_ANONYMOUS);
    }
    CHECK_EQ(arena_memory.region_count, wide_memory.region_count);

    // Where the windows differ: a fixed-address program, MAP_32BIT and a hint below the arena need
    // room there, which only the wide window has; in the other the hint goes where the layout puts it.
    CHECK_EQ(mm_place(&wide, 0x400000, 0x10000, RX, 1), 0x400000);
    CHECK_EQ(mm_place(&arena, 0x400000, 0x10000, RX, 1), -LINUX_ENOMEM);
    uint64_t low[6] = {0, PAGE, PROT_RW, ANONYMOUS_PRIVATE | MAP_32BIT, 0, 0};
    CHECK_EQ(mm_map(&wide, low, NULL), 0x80000000 - PAGE);
    CHECK_EQ(mm_map(&arena, low, NULL), -LINUX_ENOMEM);
    uint64_t hinted[6] = {0x10000000, PAGE, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
    CHECK_EQ(mm_map(&wide, hinted, NULL), 0x10000000);
    int64_t placed = mm_map(&arena, hinted, NULL);
    CHECK(placed >= (int64_t)MM_ARENA && placed < (int64_t)MM_ARENA_END);

    // A loader without an MmSpace (Windows) gets the same places, skipping what the host has.
    GuestMemory loader = empty();
    taken = MM_ARENA_END - stack_bytes;
    CHECK_EQ(mm_place_with(&loader, 0, stack_bytes, fake_take, NULL), MM_ARENA_END - 2 * stack_bytes);
    taken = 0;
    CHECK_EQ(mm_place_with(&loader, MM_ARENA_PROGRAMS, 0x23000, fake_take, NULL), MM_ARENA_PROGRAMS);

    guest_regions_dispose(&arena_memory);
    guest_regions_dispose(&wide_memory);
}

// The page size belongs to the guest's ABI, and a host with smaller pages runs it.
static void abi_page_sizes(void) {
    CHECK_EQ(guest_abi_x86_64.page_size, 4096);
    CHECK_EQ(guest_abi_aarch64.page_size, 16384);
    CHECK(!guest_abi_check_host_page(&guest_abi_x86_64, 4096));
    CHECK(guest_abi_check_host_page(&guest_abi_x86_64, 16384));
    CHECK(!guest_abi_check_host_page(&guest_abi_aarch64, 4096));
    CHECK(!guest_abi_check_host_page(&guest_abi_aarch64, 16384));
    CHECK(guest_abi_check_host_page(&guest_abi_aarch64, 65536));
    CHECK(guest_abi_check_host_page(&guest_abi_aarch64, 0));
}

// aarch64's 16 KiB guest pages, whatever the host's are: addresses that are only 4 KiB aligned
// are EINVAL, lengths round up to 16 KiB, and partial changes split mappings at 16 KiB.
static void large_guest_pages(void) {
    enum { GPAGE = 16384, SMALL = 4096 };
    GuestMemory memory = {.page_size = guest_abi_aarch64.page_size};
    MmSpace space = {.memory = &memory, .low = LOW, .high = HIGH, .host = &fake_host};
    unaligned = 0;

    // A one-byte mapping takes a whole guest page at a guest-page boundary.
    uint64_t args[6] = {0, 1, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
    int64_t one = mm_map(&space, args, NULL);
    CHECK_EQ(one, HIGH - GPAGE);
    CHECK_EQ(tracked_bytes(&memory), GPAGE);
    // A hint inside a guest page is rounded down to it.
    args[0] = LOW + GPAGE + SMALL;
    args[1] = 3 * GPAGE - SMALL;
    int64_t block = mm_map(&space, args, NULL);
    CHECK_EQ(block, LOW + GPAGE);
    CHECK_EQ(tracked_bytes(&memory), 4 * GPAGE);
    // MAP_FIXED and file offsets need guest-page alignment, not the host's.
    uint64_t fixed[6] = {LOW + 8 * GPAGE + SMALL, GPAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED, 0, 0};
    CHECK_EQ(mm_map(&space, fixed, NULL), -LINUX_EINVAL);
    uint64_t file[6] = {0, GPAGE, PROT_RW, 0x02, 0, SMALL};
    MmSource source = {.host_file = -1};
    CHECK_EQ(mm_map(&space, file, &source), -LINUX_EINVAL);

    // munmap and mprotect: a start inside a guest page is EINVAL; a short length covers the page.
    CHECK_EQ(mm_unmap(&space, (uint64_t)block + SMALL, SMALL), -LINUX_EINVAL);
    CHECK_EQ(mm_protect(&space, (uint64_t)block + SMALL, SMALL, 1), -LINUX_EINVAL);
    CHECK_EQ(mm_protect(&space, (uint64_t)block + GPAGE, 1, 1), 0);
    CHECK_EQ(memory.region_count, 4);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + GPAGE - 1), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + GPAGE), GUEST_READ | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + 2 * GPAGE - 1), GUEST_READ | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + 2 * GPAGE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(mm_unmap(&space, (uint64_t)block + GPAGE, SMALL), 0);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + 2 * GPAGE - 1), 0);
    CHECK_EQ(permissions_at(&memory, (uint64_t)block + 2 * GPAGE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(tracked_bytes(&memory), 3 * GPAGE);
    CHECK_EQ(mm_advise(&space, (uint64_t)block + SMALL, SMALL, 4), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, (uint64_t)block, 1, 4), 0);

    // mremap: the old address must be guest-page aligned, and the sizes round to guest pages.
    uint64_t remap[6] = {(uint64_t)one + SMALL, SMALL, 2 * SMALL, 1, 0, 0};
    CHECK_EQ(mm_remap(&space, remap), -LINUX_EINVAL);
    remap[0] = (uint64_t)one;
    CHECK_EQ(mm_remap(&space, remap), one); // 4 KiB to 8 KiB: still one guest page
    remap[2] = GPAGE + 1;
    int64_t grown = mm_remap(&space, remap);
    CHECK(grown > 0 && !((uint64_t)grown & (GPAGE - 1)));
    CHECK_EQ(permissions_at(&memory, (uint64_t)grown + 2 * GPAGE - 1), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, (uint64_t)grown + 2 * GPAGE), 0);

    // mincore: guest-page aligned starts, and a short length covers the guest page.
    CHECK_EQ(mm_mincore(&space, (uint64_t)block + SMALL, SMALL, 0), -LINUX_EINVAL);
    CHECK_EQ(mm_mincore(&space, (uint64_t)block + GPAGE, 1, 0), -LINUX_ENOMEM);

    // brk grows and shrinks in guest pages.
    uint64_t start = LOW + 0x100000, brk = start;
    CHECK_EQ(mm_brk(&space, start, &brk, start + 1), start + 1);
    CHECK_EQ(permissions_at(&memory, start + GPAGE - 1), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&memory, start + GPAGE), 0);
    CHECK_EQ(mm_brk(&space, start, &brk, start + GPAGE + SMALL), start + GPAGE + SMALL);
    CHECK_EQ(permissions_at(&memory, start + 2 * GPAGE - 1), RW | GUEST_ANONYMOUS);
    CHECK_EQ(mm_brk(&space, start, &brk, start + SMALL), start + SMALL);
    CHECK_EQ(permissions_at(&memory, start + GPAGE), 0);
    CHECK_EQ(permissions_at(&memory, start), RW | GUEST_ANONYMOUS);

    // The free-range search keeps guest-page alignment below a mapping that ends mid-page.
    GuestMemory search = {.page_size = GPAGE};
    CHECK_EQ(mm_record_map(&search, 0xf0000 + SMALL, SMALL, RW), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0xf4000, GPAGE), 0xf0000 - GPAGE);

    CHECK_EQ(unaligned, 0);
    guest_regions_dispose(&memory);
    guest_regions_dispose(&search);
}

// mm_advise_discarding: what a host whose madvise only advises (macOS, Windows) is asked to discard,
// by the mapping there, and what Linux refuses before anything is discarded.
typedef struct {
    uint64_t start, size;
    unsigned kind, access;
} Discarded;
static Discarded discarded[8];
static unsigned discard_count;

static int record_discard(const MmSpace *space, uint64_t start, uint64_t size, unsigned kind, unsigned access,
                          void *context) {
    (void)space, (void)context;
    if (discard_count < 8) discarded[discard_count] = (Discarded){start, size, kind, access};
    ++discard_count;
    return 0;
}

static int discarding_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(space, start, size, advice, record_discard, NULL);
}

static void advise_discarding(void) {
    enum { DONTNEED = 4, FREE = 8, REMOVE = 9, DONTFORK = 10, WILLNEED = 3, DONTNEED_LOCKED = 24 };
    static const MmHost host = {.map = fake_map, .unmap = fake_change, .protect = fake_protect,
                                .advise = discarding_advise};
    GuestMemory memory = empty();
    MmSpace space = {.memory = &memory, .low = LOW, .high = HIGH, .host = &host};
    // Private anonymous, a private file mapping (read-only), shared memory, the stack, side by side.
    uint64_t anonymous = LOW, file = LOW + 2 * PAGE, shared = LOW + 4 * PAGE, stack = LOW + 6 * PAGE;
    CHECK_EQ(mm_record_map(&memory, anonymous, 2 * PAGE, RW | GUEST_ANONYMOUS), 0);
    CHECK_EQ(mm_record_map(&memory, file, 2 * PAGE, GUEST_READ), 0);
    CHECK_EQ(mm_record_map(&memory, shared, 2 * PAGE, RW | GUEST_SHARED | GUEST_ANONYMOUS), 0);
    memory.stack = (GuestRegion){.start = {stack}, .size = 2 * PAGE, .permissions = RW};

    // MADV_DONTNEED across all four: each private part once, in order; the shared one not at all.
    discard_count = 0;
    CHECK_EQ(mm_advise(&space, anonymous + PAGE, 6 * PAGE, DONTNEED), 0);
    CHECK_EQ(discard_count, 3);
    CHECK_EQ(discarded[0].start, anonymous + PAGE);
    CHECK_EQ(discarded[0].size, PAGE);
    CHECK_EQ(discarded[0].kind, MM_DISCARD_ANONYMOUS);
    CHECK_EQ(discarded[0].access, mm_host_access(RW | GUEST_ANONYMOUS));
    CHECK_EQ(discarded[1].start, file);
    CHECK_EQ(discarded[1].size, 2 * PAGE);
    CHECK_EQ(discarded[1].kind, MM_DISCARD_FILE);
    CHECK_EQ(discarded[1].access, mm_host_access(GUEST_READ));
    CHECK_EQ(discarded[2].start, stack);
    CHECK_EQ(discarded[2].size, PAGE);
    CHECK_EQ(discarded[2].kind, MM_DISCARD_ANONYMOUS);
    // MADV_DONTNEED_LOCKED the same.
    discard_count = 0;
    CHECK_EQ(mm_advise(&space, file, PAGE, DONTNEED_LOCKED), 0);
    CHECK_EQ(discard_count, 1);
    CHECK_EQ(discarded[0].kind, MM_DISCARD_FILE);

    // MADV_FREE: private anonymous memory only, and nothing discarded when any of the range is not.
    discard_count = 0;
    CHECK_EQ(mm_advise(&space, anonymous, 2 * PAGE, FREE), 0);
    CHECK_EQ(discard_count, 1);
    discard_count = 0;
    CHECK_EQ(mm_advise(&space, anonymous, 3 * PAGE, FREE), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, shared, PAGE, FREE), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, stack, PAGE, FREE), 0);
    CHECK_EQ(discard_count, 1);

    // MADV_REMOVE: not on private memory; a shared object's pages this host cannot free.
    discard_count = 0;
    CHECK_EQ(mm_advise(&space, anonymous, PAGE, REMOVE), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, file, PAGE, REMOVE), -LINUX_EACCES);
    CHECK_EQ(mm_advise(&space, shared, PAGE, REMOVE), -LINUX_EOPNOTSUPP);
    // Advice that only advises discards nothing, nor does fork advice (core keeps its flags).
    CHECK_EQ(mm_advise(&space, anonymous, 8 * PAGE, WILLNEED), 0);
    CHECK_EQ(mm_advise(&space, anonymous, 2 * PAGE, DONTFORK), 0);
    CHECK_EQ(discard_count, 0);
    CHECK_EQ(permissions_at(&memory, anonymous), RW | GUEST_ANONYMOUS | GUEST_DONTFORK);

    // Locked memory: MADV_DONTNEED refused by mm_advise, MADV_DONTNEED_LOCKED discards it.
    CHECK_EQ(mm_record_map(&memory, anonymous, 2 * PAGE, RW | GUEST_ANONYMOUS | GUEST_LOCKED), 0);
    CHECK_EQ(mm_advise(&space, anonymous, PAGE, DONTNEED), -LINUX_EINVAL);
    CHECK_EQ(mm_advise(&space, anonymous, PAGE, DONTNEED_LOCKED), 0);
    CHECK_EQ(discard_count, 1);
    // A hole is ENOMEM, before the host hears of it.
    CHECK_EQ(mm_advise(&space, stack, 4 * PAGE, DONTNEED), -LINUX_ENOMEM);
    CHECK_EQ(discard_count, 1);
    guest_regions_dispose(&memory);
}

// mm_pages_touched: a page is untouched when no byte of it is, whichever of the two has larger pages.
static void pages_touched(void) {
    unsigned char map[4];
    memset(map, 1, sizeof(map));
    mm_pages_touched(map, 0x4000, 0x5000, 0x6000); // the second of page 1's four host pages
    CHECK(map[0] && !map[1] && map[2] && map[3]);
    mm_pages_touched(map, 0x4000, 0xf000, 0x10000); // the last of page 3's
    CHECK(map[0] && !map[1] && map[2] && !map[3]);
    mm_pages_touched(map, 0x4000, 0x4000, 0x4000); // none
    CHECK(map[0] && map[2]);
    memset(map, 1, sizeof(map));
    mm_pages_touched(map, 0x1000, 0x1000, 0x3000); // host pages of several of the guest's
    CHECK(map[0] && !map[1] && !map[2] && map[3]);
}

// mm_fork_copy: two memories at the same guest addresses, each on a buffer of its own
// (GuestMemory.fixed_backing). Private memory is copied, MADV_WIPEONFORK memory is zero, DONTFORK
// memory is left out, shared memory goes to MmHost.share, the stack and the region list come along.
enum { FORK_BASE = 0x400000, FORK_PAGES = 16 };
static unsigned shares, share_offsets_ok;

static int buffer_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    (void)access, (void)flags, (void)source, (void)offset;
    memset(space->memory->fixed_backing + (start - space->memory->fixed_start), 0, (size_t)size);
    return 0;
}
static int buffer_share(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                        uint64_t from_start) {
    (void)access;
    ++shares;
    share_offsets_ok += start == from_start && from != space;
    memcpy(space->memory->fixed_backing + (start - space->memory->fixed_start),
           from->memory->fixed_backing + (from_start - from->memory->fixed_start), (size_t)size);
    return 0;
}
static const MmHost buffer_host = {.map = buffer_map, .unmap = fake_change, .protect = fake_protect,
                                   .advise = fake_advise, .share = buffer_share};

static void fork_copy(void) {
    static unsigned char parent_bytes[FORK_PAGES * PAGE], child_bytes[FORK_PAGES * PAGE];
    GuestMemory parent = {.page_size = PAGE, .fixed_start = FORK_BASE, .fixed_end = FORK_BASE + FORK_PAGES * PAGE,
                          .fixed_backing = parent_bytes};
    GuestMemory child = parent;
    child.fixed_backing = child_bytes;
    memset(parent_bytes, 0xa5, sizeof(parent_bytes));
    memset(child_bytes, 0x11, sizeof(child_bytes));
    CHECK_EQ(mm_record_map(&parent, FORK_BASE, 2 * PAGE, RW | GUEST_ANONYMOUS), 0);
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 2 * PAGE, PAGE, RX), 0);
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 3 * PAGE, PAGE, RW | GUEST_WIPEONFORK), 0);
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 4 * PAGE, PAGE, RW | GUEST_DONTFORK), 0);
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 5 * PAGE, 2 * PAGE, RW | GUEST_SHARED), 0);
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 7 * PAGE, PAGE, 0), 0); // no access: copied all the same
    CHECK_EQ(mm_record_map(&parent, FORK_BASE + 8 * PAGE, PAGE, GUEST_ANONYMOUS), 0); // and anonymous
    parent.stack = (GuestRegion){.start = {FORK_BASE + 12 * PAGE}, .size = 4 * PAGE, .permissions = RW};
    MmSpace from = {.memory = &parent, .low = FORK_BASE, .high = FORK_BASE + FORK_PAGES * PAGE, .host = &buffer_host};
    MmSpace to = from;
    to.memory = &child;
    CHECK_EQ(mm_fork_copy(&to, &from), 0);
    CHECK_EQ(child.region_count, parent.region_count - 1);
    CHECK_EQ(permissions_at(&child, FORK_BASE), RW | GUEST_ANONYMOUS);
    CHECK_EQ(permissions_at(&child, FORK_BASE + 2 * PAGE), RX);
    CHECK_EQ(permissions_at(&child, FORK_BASE + 4 * PAGE), 0);
    CHECK_EQ(permissions_at(&child, FORK_BASE + 5 * PAGE), RW | GUEST_SHARED);
    CHECK_EQ(child_bytes[0], 0xa5);
    CHECK_EQ(child_bytes[3 * PAGE - 1], 0xa5);
    CHECK_EQ(child_bytes[3 * PAGE], 0);         // MADV_WIPEONFORK
    CHECK_EQ(child_bytes[4 * PAGE], 0x11);      // MADV_DONTFORK: never mapped
    CHECK_EQ(child_bytes[7 * PAGE], 0xa5);      // no access: copied, as Linux's fork copies every page
    CHECK_EQ(child_bytes[8 * PAGE], 0);         // anonymous, no access: a host that cannot say which
                                                // pages were touched has none copied
    CHECK_EQ(child_bytes[12 * PAGE + 5], 0xa5); // the stack
    CHECK_EQ(child.stack.start.value, parent.stack.start.value);
    CHECK_EQ(child.stack.size, parent.stack.size);
    CHECK_EQ(shares, 1);
    CHECK_EQ(share_offsets_ok, 1);
    // A host that cannot share: a shared mapping cannot be forked into another space.
    GuestMemory lone = child;
    lone.region_root = NULL;
    lone.regions = NULL;
    lone.region_count = 0;
    MmSpace without = to;
    without.memory = &lone;
    MmHost no_share = buffer_host;
    no_share.share = NULL;
    without.host = &no_share;
    CHECK_EQ(mm_fork_copy(&without, &from), -LINUX_ENOSYS);
    guest_regions_dispose(&lone);
    guest_regions_dispose(&parent);
    guest_regions_dispose(&child);
}

// Private file mappings name their file (GuestRegion.file, MmHost.file_keep): one MmFile per file of a
// memory, its place in the file kept through splits, joins and moves, held while a region of some
// memory names it; and a fork into another space maps the file again and copies only the pages the
// parent wrote (MmHost.unwritten). The memories are buffers as fork_copy's; the file is a buffer too.
enum { FILE_PAGES = 8, FILE_HANDLE = 7 };
static unsigned char file_bytes[FILE_PAGES * PAGE];
static unsigned char written_pages[FORK_PAGES]; // the parent's pages it wrote, by page of its buffer
static unsigned keeps, drops, file_maps, file_maps_from_kept;

static int file_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    (void)access, (void)flags;
    unsigned char *at = space->memory->fixed_backing + (start - space->memory->fixed_start);
    if (!source) return memset(at, 0, (size_t)size), 0;
    ++file_maps;
    file_maps_from_kept += source->host_file == FILE_HANDLE + 100;
    memcpy(at, file_bytes + offset, (size_t)size);
    return 0;
}
static int file_keep(int64_t host_file, int64_t *handle, uint64_t identity[2]) {
    ++keeps;
    *handle = host_file + 100;
    identity[0] = 1;
    identity[1] = (uint64_t)host_file;
    return 0;
}
static void file_drop(int64_t handle) {
    (void)handle;
    ++drops;
}
static int file_unwritten(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    for (uint64_t i = 0; i < size / PAGE; ++i) map[i] = !written_pages[(start - space->memory->fixed_start) / PAGE + i];
    return 0;
}
static int file_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    (void)flags;
    unsigned char *base = space->memory->fixed_backing - space->memory->fixed_start;
    memmove(base + to, base + old, (size_t)(old_size < new_size ? old_size : new_size));
    return 0;
}
static const MmHost file_host = {.map = file_map, .unmap = fake_change, .protect = fake_protect,
                                 .advise = fake_advise, .move = file_move, .file_keep = file_keep,
                                 .file_drop = file_drop, .unwritten = file_unwritten};

static const GuestRegion *region_at(const GuestMemory *memory, uint64_t address) {
    size_t index;
    return mm_find_region(memory, address, &index) ? guest_region_at(memory, index) : NULL;
}

// Reuse by identity even across promotion, collisions, deletion and
// rebalance. Each surviving VMA owns a hold, the accelerator owns none.
static void indexed_files(void) {
    GuestMemory m = empty();
    MmSpace space = {.memory = &m, .host = &file_host};
    unsigned held = keeps - drops;
    MmMetrics work = {0};
    MmMetrics *saved = mm_metrics;
    enum { N = 193 };
    MmFile *files[N];
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) mm_metrics = &work;
        for (int i = 0; i < N; ++i) {
            unsigned k = (i * 37) % N;
            MmSource source = {.host_file = 1 + k * 256};
            uint64_t at = (1 + 2 * (pass * N + k)) * PAGE;
            CHECK_EQ(mm_record_map_file(&space, at, PAGE, RW, (KernelObjectId){0}, 0, &source, 0), 0);
            MmFile *file = region_at(&m, at)->file;
            if (!pass) files[k] = file;
            CHECK(file && file == files[k]);
            CHECK_EQ(file->refs, pass + 1);
        }
    }
    mm_metrics = saved;
    CHECK_EQ(work.work[MM_FILE_REF].calls, N);
    CHECK_EQ(work.work[MM_FILE_REF].collisions, 0);
    CHECK(work.work[MM_FILE_REF].probes < 4 * N);
    for (int i = 0; i < N; ++i) {
        unsigned k = (i * 43) % N;
        CHECK_EQ(mm_record_unmap(&m, (1 + 2 * k) * PAGE, PAGE), 0);
        CHECK_EQ(files[k]->refs, 1);
        CHECK(mm_find_file(&m, files[k]->identity, file_drop) == files[k]);
        CHECK_EQ(mm_record_unmap(&m, (1 + 2 * (N + k)) * PAGE, PAGE), 0);
    }
    CHECK_EQ(keeps - drops, held);
    guest_regions_dispose(&m);
}

static void file_mappings(void) {
    static unsigned char parent_bytes[FORK_PAGES * PAGE], child_bytes[FORK_PAGES * PAGE];
    for (int i = 0; i < FILE_PAGES; ++i) memset(file_bytes + i * PAGE, 'A' + i, PAGE);
    GuestMemory parent = {.page_size = PAGE, .fixed_start = FORK_BASE, .fixed_end = FORK_BASE + FORK_PAGES * PAGE,
                          .fixed_backing = parent_bytes};
    MmSpace from = {.memory = &parent, .low = FORK_BASE, .high = FORK_BASE + FORK_PAGES * PAGE, .host = &file_host};
    MmSource source = {.host_file = FILE_HANDLE};
    const uint64_t PRIVATE_FIXED = 0x12;
    // Two mappings of the file, the second where the first leaves off in memory and in the file: one
    // region, one MmFile (the second keep let go of at once).
    uint64_t first[6] = {FORK_BASE, 2 * PAGE, PROT_RW, PRIVATE_FIXED, 3, PAGE};
    uint64_t second[6] = {FORK_BASE + 2 * PAGE, 2 * PAGE, PROT_RW, PRIVATE_FIXED, 3, 3 * PAGE};
    CHECK_EQ(mm_map(&from, first, &source), (int64_t)FORK_BASE);
    CHECK_EQ(mm_map(&from, second, &source), (int64_t)(FORK_BASE + 2 * PAGE));
    CHECK_EQ(parent.region_count, 1);
    CHECK_EQ(keeps, 2);
    CHECK_EQ(drops, 1);
    const GuestRegion *region = region_at(&parent, FORK_BASE);
    CHECK(region && region->file && region->file_offset == PAGE && region->size == 4 * PAGE);
    MmFile *file = region->file;
    // Anonymous memory next to it with the same protection stays a region of its own, as do the pieces
    // an mprotect makes, each at its place in the file.
    uint64_t anonymous[6] = {FORK_BASE + 4 * PAGE, PAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED, (uint64_t)-1, 0};
    CHECK_EQ(mm_map(&from, anonymous, NULL), (int64_t)(FORK_BASE + 4 * PAGE));
    CHECK_EQ(parent.region_count, 2);
    CHECK(region_at(&parent, FORK_BASE + 4 * PAGE)->file == NULL);
    CHECK_EQ(mm_protect(&from, FORK_BASE + PAGE, PAGE, 1), 0);
    CHECK_EQ(parent.region_count, 4);
    region = region_at(&parent, FORK_BASE + 2 * PAGE);
    CHECK(region && region->file == file && region->file_offset == 3 * PAGE);
    CHECK_EQ(region_at(&parent, FORK_BASE + PAGE)->file_offset, 2 * PAGE);
    CHECK_EQ(file->refs, 3);
    // The parent wrote its first page; its third it did not (the bytes there are the file's, whatever
    // this buffer says): the child has the first copied, the rest from the file.
    memset(parent_bytes, 'W', PAGE);
    written_pages[0] = 1;
    memset(parent_bytes + 2 * PAGE, '?', PAGE);
    memset(parent_bytes + 4 * PAGE, 'n', PAGE);
    GuestMemory child = parent;
    child.region_root = NULL;
    child.regions = NULL;
    child.region_count = 0;
    child.fixed_backing = child_bytes;
    MmSpace to = from;
    to.memory = &child;
    file_maps = file_maps_from_kept = 0;
    CHECK_EQ(mm_fork_copy(&to, &from), 0);
    CHECK_EQ(child.region_count, parent.region_count);
    CHECK_EQ(file_maps, 3);
    CHECK_EQ(file_maps_from_kept, 3);
    CHECK_EQ(child_bytes[0], 'W');               // written: the parent's copy
    CHECK_EQ(child_bytes[PAGE], 'C');            // never written: the file's, at the region's offset
    CHECK_EQ(child_bytes[2 * PAGE + 9], 'D');    // not this buffer's '?': not copied
    CHECK_EQ(child_bytes[4 * PAGE], 'n');        // anonymous memory: copied
    CHECK_EQ(region_at(&child, FORK_BASE + 2 * PAGE)->file, file);
    CHECK_EQ(file->refs, 6);
    // A move keeps the mapping's place in the file.
    uint64_t move[6] = {FORK_BASE + 3 * PAGE, PAGE, PAGE, LINUX_MREMAP_MAYMOVE | LINUX_MREMAP_FIXED,
                        FORK_BASE + 10 * PAGE, 0};
    CHECK_EQ(mm_remap(&from, move), (int64_t)(FORK_BASE + 10 * PAGE));
    region = region_at(&parent, FORK_BASE + 10 * PAGE);
    CHECK(region && region->file == file && region->file_offset == 4 * PAGE);
    // The file goes with the last region of any memory that names it.
    CHECK_EQ(mm_unmap(&from, FORK_BASE, FORK_PAGES * PAGE), 0);
    CHECK_EQ(drops, 1);
    CHECK_EQ(mm_unmap(&to, FORK_BASE, FORK_PAGES * PAGE), 0);
    CHECK_EQ(drops, 2);
    CHECK_EQ(keeps, drops);
    // A host that keeps no file: no region names one, and a fork copies.
    MmHost keeps_none = file_host;
    keeps_none.file_keep = NULL;
    from.host = &keeps_none;
    CHECK_EQ(mm_map(&from, first, &source), (int64_t)FORK_BASE);
    CHECK(region_at(&parent, FORK_BASE)->file == NULL);
    CHECK_EQ(mm_unmap(&from, FORK_BASE, 2 * PAGE), 0);
    CHECK_EQ(keeps, 2);
    guest_regions_dispose(&parent);
    guest_regions_dispose(&child);
}

// Compare the top-down search with an exhaustive page bitmap, including loader order,
// an intervening stack and shared views that reserve the whole 64 KiB granule.
static void fragmented_search(void) {
    enum { PAGES = 160, N = 47 };
    GuestRegion ranges[N];
    GuestMemory mem = empty();
    mem.regions = ranges;
    mem.region_count = N;
    mem.stack = (GuestRegion){.start = {119 * PAGE}, .size = 3 * PAGE, .permissions = RW};
    unsigned char busy[PAGES] = {0};
    memset(busy + 119, 1, 3);
    for (unsigned i = 0; i < N; ++i) {
        unsigned page = 15 + 3 * ((i * 13) % N);
        if (page >= 119 && page < 122) page = 118;
        int shared = i % 15 == 0;
        ranges[i] = (GuestRegion){.start = {page * PAGE}, .size = PAGE,
                                  .permissions = RW | (shared ? GUEST_SHARED : 0)};
        if (shared) memset(busy + (page & ~15u), 1, 16);
        else busy[page] = 1;
    }
    for (unsigned high = 1; high <= PAGES; ++high) {
        for (unsigned n = 1; n <= 9; ++n) {
            unsigned run = 0, at = 0;
            for (unsigned i = high - 1; i; --i) {
                run = busy[i] ? 0 : run + 1;
                if (run == n) { at = i; break; }
            }
            CHECK_EQ(mm_find_free(&mem, PAGE, high * PAGE, n * PAGE), at * PAGE);
        }
    }
}

// Exhaustive reference on a small page bitmap. Enumerate every legal
// reservation before applying the hint preference, without using the
// allocator's interval arithmetic. Include a stack, unordered regions,
// padding on both sides of a shared file view, and unaligned window ends.
static void placement_bitmap(void) {
    enum { PAGES = 160 };
    for (unsigned page = PAGE; page <= MM_GRANULE; page *= 4) {
        unsigned unit = (unsigned)MM_GRANULE / page;
        GuestRegion regions[] = {
            {.start = {111 * page}, .size = 5 * page},
            {.start = {37 * page}, .size = 2 * page, .permissions = GUEST_SHARED},
            {.start = {19 * page}, .size = 3 * page},
        };
        GuestMemory memory = {.page_size = page, .regions = regions, .region_count = 3,
                              .stack = {.start = {85 * page}, .size = 3 * page}};
        unsigned char busy[PAGES] = {0};
        memset(busy + 19, 1, 3);
        memset(busy + 85, 1, 3);
        memset(busy + 111, 1, 5);
        for (unsigned i = 37; i < 39; ++i) memset(busy + i / unit * unit, 1, unit);

        for (unsigned lead = 0; lead < unit; ++lead) {
            for (unsigned size = 1; size <= 2 * unit + 1; size += 3) {
                unsigned span = ((size + lead + unit - 1) / unit) * unit;
                unsigned char fits[PAGES] = {0};
                unsigned highest = 0;
                for (unsigned i = unit; i + span <= PAGES - 1; i += unit) {
                    if (i < 3 || memchr(busy + i, 1, span)) continue;
                    fits[i] = 1;
                    highest = i;
                }
                for (unsigned h = 0; h < PAGES; ++h) {
                    unsigned best = highest;
                    if (h >= 3 && h < PAGES - 1) {
                        unsigned base = h / unit * unit;
                        if (fits[base]) best = base;
                        else if (base + unit < PAGES && fits[base + unit]) {
                            // A free hint can be in the trailing padding of
                            // the shared view. A real intervening VMA blocks it.
                            unsigned i = h;
                            if (i >= 39 && i / unit == 38 / unit) i = base + unit;
                            while (i < base + unit && !busy[i]) ++i;
                            if (i == base + unit) best = i;
                        }
                    }
                    MmPlacement request = {.arena = {3 * page, (PAGES - 1) * page}, .size = size * page,
                                           .alignment = MM_GRANULE, .lead = lead * page, .hint = h * page + 7};
                    int64_t want = best ? (int64_t)(best + lead) * page : -LINUX_ENOMEM;
                    CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), want);
                }
            }
        }
    }
}

typedef struct {
    uint64_t at[4];
    unsigned count;
    int error;
} Refusals;

static int refuse(void *context, uint64_t start, uint64_t size) {
    Refusals *calls = context;
    CHECK_EQ(size, PAGE);
    if (calls->count >= 4) return -LINUX_EIO;
    calls->at[calls->count++] = start;
    return calls->error;
}

static int grow_window(const MmSpace *space, uint64_t high, MmSpace *grown) {
    unsigned *calls = space->context;
    ++*calls;
    *grown = *space;
    grown->high = high;
    return 0;
}

static void placement_growth(void) {
    GuestMemory memory = empty();
    MmHost host = fake_host;
    host.grow = grow_window;
    unsigned calls = 0;
    MmSpace window = {.memory = &memory, .low = MM_GRANULE, .high = 2 * MM_GRANULE,
                      .use_window_arena = 1, .host = &host, .context = &calls,
                      .map_32bit_limit = UINT64_C(1) << 31};
    uint64_t args[6] = {0, 2 * MM_GRANULE, PROT_RW, ANONYMOUS_SHARED | MAP_32BIT, 0, 0};
    CHECK_EQ(mm_map(&window, args, NULL), -LINUX_ENOMEM);
    CHECK_EQ(calls, 0);
    args[3] = ANONYMOUS_SHARED;
    CHECK_EQ(mm_map(&window, args, NULL), 3 * MM_GRANULE);
    CHECK_EQ(calls, 1);
    guest_regions_dispose(&memory);

    // A shared file at the top must move to grow. Keep the original
    // displacement and reserve both granules of the new view.
    memory = empty();
    window.high = 8 * MM_GRANULE;
    MmSource file = {.host_file = 3};
    uint64_t view[6] = {0, PAGE, PROT_RW, 0x01, 3, PAGE};
    uint64_t old = 7 * MM_GRANULE + PAGE;
    CHECK_EQ(mm_map(&window, view, &file), old);
    uint64_t move[6] = {old, PAGE, MM_GRANULE, LINUX_MREMAP_MAYMOVE, 0, 0};
    CHECK_EQ(mm_remap(&window, move), 5 * MM_GRANULE + PAGE);
    CHECK_EQ(mm_find_free(&memory, window.low, old - PAGE, PAGE), 5 * MM_GRANULE - PAGE);
    CHECK_EQ(permissions_at(&memory, old), 0);
    CHECK_EQ(calls, 1);
    guest_regions_dispose(&memory);
}

static void placement_bounds(void) {
    GuestMemory memory = empty();
    MmPlacement request = {.arena = {PAGE, 4 * PAGE}, .size = PAGE, .alignment = PAGE, .hint = 2 * PAGE};
    Refusals calls = {.error = -LINUX_EEXIST};
    CHECK_EQ(mm_allocate(&memory, request, refuse, &calls), -LINUX_ENOMEM);
    CHECK_EQ(calls.count, 3);
    CHECK_EQ(calls.at[0], 2 * PAGE);
    CHECK_EQ(calls.at[1], 3 * PAGE);
    CHECK_EQ(calls.at[2], PAGE);
    calls = (Refusals){.error = -LINUX_EIO};
    CHECK_EQ(mm_allocate(&memory, request, refuse, &calls), -LINUX_EIO);
    CHECK_EQ(calls.count, 1);
    CHECK_EQ(memory.region_count, 0);
    request.alignment = 3 * PAGE;
    CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), -LINUX_EINVAL);
    request.alignment = MM_GRANULE;
    request.lead = MM_GRANULE;
    CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), -LINUX_EINVAL);
    request.lead = PAGE;
    request.size = UINT64_MAX;
    CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), -LINUX_ENOMEM);
    request.size = UINT64_MAX - PAGE;
    CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), -LINUX_ENOMEM);

    MmSpace window = {.memory = &memory, .low = MM_GRANULE, .high = UINT64_C(1) << 34,
                      .use_window_arena = 1, .arena_end = UINT64_C(1) << 32,
                      .map_32bit_limit = UINT64_C(1) << 31, .host = &fake_host};
    uint64_t args[6] = {window.arena_end + PAGE, PAGE, PROT_RW, ANONYMOUS_PRIVATE | MAP_32BIT, 0, 0};
    CHECK_EQ(mm_map(&window, args, NULL), window.map_32bit_limit - PAGE);
    args[3] = ANONYMOUS_PRIVATE;
    CHECK_EQ(mm_map(&window, args, NULL), args[0]);
    args[0] = UINT64_MAX;
    CHECK_EQ(mm_map(&window, args, NULL), window.arena_end - PAGE);
    guest_regions_dispose(&memory);
}

// Same live array, different lookup engines. Exercise ends, gaps, split
// and coalesced permissions, the independent stack and shared padding.
static void indexed_regions(void) {
    GuestMemory memory = empty();
    for (unsigned i = 0; i < 96; ++i) {
        uint64_t start = (1 + 3 * ((i * 37) % 96)) * PAGE;
        CHECK_EQ(mm_record_map(&memory, start, PAGE * 2, RW | (i % 11 ? 0 : GUEST_SHARED)), 0);
    }
    memory.stack = (GuestRegion){.start = {300 * PAGE}, .size = 5 * PAGE, .permissions = RW};
    for (unsigned round = 0; round < 3; ++round) {
        CHECK(memory.regions_indexed);
        GuestMemory linear = memory;
        linear.regions_indexed = 0;
        for (unsigned i = 1; i < 315; ++i) {
            uint64_t addr = i * PAGE - (round & 1);
            size_t a = SIZE_MAX, b = SIZE_MAX;
            CHECK_EQ(mm_find_region(&memory, addr, &a), mm_find_region(&linear, addr, &b));
            CHECK_EQ(a, b);
            a = b = 7;
            CHECK_EQ(guest_memory_region_near(&memory, addr, &a), guest_memory_region_near(&linear, addr, &b));
            CHECK_EQ(a, b);
            for (unsigned mask = GUEST_READ; mask <= RW; ++mask) {
                GuestAddress at = {addr};
                CHECK_EQ(guest_memory_prefix(&memory, at, 3 * PAGE, mask),
                         guest_memory_prefix(&linear, at, 3 * PAGE, mask));
            }
            for (unsigned n = 1; n <= 4; ++n) {
                CHECK_EQ(mm_range_free(&memory, addr, n * PAGE), mm_range_free(&linear, addr, n * PAGE));
                CHECK_EQ(mm_find_free(&memory, PAGE, i * PAGE, n * PAGE),
                         mm_find_free(&linear, PAGE, i * PAGE, n * PAGE));
            }
        }
        if (!round) CHECK_EQ(mm_record_protect(&memory, 4 * PAGE, PAGE, GUEST_READ), 0);
        else CHECK_EQ(mm_record_unmap(&memory, 4 * PAGE, 9 * PAGE), 0);
    }
    guest_regions_dispose(&memory);

    // Overlapping loader entries can have different permissions. Keep
    // checking later entries until one satisfies the requested access.
    memory = empty();
    memory.region_count = 24;
    memory.regions = calloc(memory.region_count, sizeof(*memory.regions));
    CHECK(memory.regions != NULL);
    if (!memory.regions) return;
    for (size_t i = 0; i < memory.region_count; ++i)
        memory.regions[i] = (GuestRegion){.start = {(24 - i) * PAGE}, .size = 2 * PAGE,
                                        .permissions = i % 2 ? GUEST_READ : RW};
    CHECK_EQ(mm_record_map(&memory, 40 * PAGE, PAGE, RW), 0);
    CHECK(!memory.regions_indexed);
    CHECK_EQ(guest_memory_prefix(&memory, (GuestAddress){2 * PAGE}, PAGE, GUEST_WRITE), PAGE);
    guest_regions_dispose(&memory);
}

// A backend retaining raw storage may change it after MM has verified
// the order. Even the reverse placement scan must not stop prematurely.
static void external_regions(void) {
    GuestMemory m = empty();
    m.regions_index_disabled = 1;
    for (unsigned i = 0; i < 32; ++i)
        CHECK_EQ(mm_record_map(&m, (2 * i + 1) * PAGE, PAGE, RW), 0);
    CHECK(m.regions && !m.region_root && !m.region_refs && !m.regions_indexed);
    if (m.regions) {
        GuestRegion high = m.regions[31];
        m.regions[31] = m.regions[0];
        m.regions[0] = high;
        size_t index = SIZE_MAX;
        CHECK(mm_find_region(&m, 63 * PAGE, &index));
        CHECK_EQ(index, 0);
        CHECK(!mm_range_free(&m, 63 * PAGE, PAGE));
        CHECK_EQ(mm_find_free(&m, PAGE, 64 * PAGE, PAGE), 62 * PAGE);
        CHECK_EQ(guest_memory_prefix(&m, (GuestAddress){63 * PAGE}, PAGE, GUEST_WRITE), PAGE);
        CHECK_EQ(mm_record_protect(&m, 63 * PAGE, PAGE, GUEST_READ), 0);
        CHECK(!m.region_root && !m.regions_indexed);
        CHECK_EQ(permissions_at(&m, 63 * PAGE), GUEST_READ);
    }
    guest_regions_dispose(&m);
    CHECK(m.regions_index_disabled);
}

// guest_region_overlapping and guest_region_find against a walk of every region, on the three
// forms a region list takes: MM's tree, a short ordered flat list, and a list MM does not order.
static void check_queries(const GuestMemory *m, uint64_t limit) {
    for (uint64_t start = 0; start < limit; start += PAGE / 2)
        for (uint64_t length = 1; length <= 6 * PAGE; length += PAGE / 2 + 1) {
            uint64_t end = start + length;
            size_t expected = 0, seen = 0;
            for (const GuestRegion *r = guest_region_next(m, NULL); r; r = guest_region_next(m, r))
                expected += r->start.value < end && r->start.value + r->size > start;
            uint64_t last = 0;
            for (const GuestRegion *r = guest_region_overlapping(m, start, end, NULL); r;
                 r = guest_region_overlapping(m, start, end, r)) {
                CHECK(r->start.value < end && r->start.value + r->size > start);
                if (m->regions_indexed) CHECK(r->start.value >= last); // address order
                last = r->start.value;
                ++seen;
            }
            CHECK_EQ(seen, expected);
        }
    for (uint64_t at = 0; at < limit; at += PAGE / 4) {
        const GuestRegion *holder = NULL;
        for (const GuestRegion *r = guest_region_next(m, NULL); r && !holder; r = guest_region_next(m, r))
            if (at - r->start.value < r->size) holder = r;
        CHECK(guest_region_find(m, at) == holder);
    }
    CHECK(!guest_region_overlapping(m, 5 * PAGE, 5 * PAGE, NULL));
}

static void region_queries(void) {
    GuestMemory tree = empty();
    for (unsigned i = 0; i < 40; ++i)
        CHECK_EQ(mm_record_map(&tree, (3 * i + 1) * PAGE, (i % 3 + 1) * PAGE, i % 2 ? RW : RX), 0);
    CHECK(tree.region_root != NULL);
    check_queries(&tree, 125 * PAGE);
    guest_regions_dispose(&tree);

    GuestMemory flat = empty();
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ(mm_record_map(&flat, (4 * i + 2) * PAGE, 2 * PAGE, RW), 0);
    check_queries(&flat, 20 * PAGE);
    guest_regions_dispose(&flat);

    GuestMemory loose = empty();
    loose.regions_index_disabled = 1;
    for (unsigned i = 0; i < 20; ++i) CHECK_EQ(mm_record_map(&loose, (2 * i + 1) * PAGE, PAGE, RW), 0);
    if (loose.regions) {
        GuestRegion first = loose.regions[0];
        loose.regions[0] = loose.regions[19];
        loose.regions[19] = first;
    }
    CHECK(!loose.regions_indexed);
    check_queries(&loose, 42 * PAGE);
    guest_regions_dispose(&loose);
}

static void dense_search(void) {
    GuestMemory m = empty();
    for (int i = 0; i < 128; ++i)
        CHECK_EQ(mm_record_map(&m, (32 + i) * PAGE, PAGE, i % 2 ? RW : RX), 0);
    MmMetrics work = {0};
    MmMetrics *saved = mm_metrics;
    mm_metrics = &work;
    for (int i = 0; i < 128; ++i) {
        MmPlacement r = {.arena = {PAGE, 160 * PAGE}, .hint = (32 + i) * PAGE,
                         .size = PAGE, .alignment = PAGE};
        CHECK_EQ(mm_allocate(&m, r, NULL, NULL), 31 * PAGE);
    }
    mm_metrics = saved;
    CHECK_EQ(work.work[MM_SEARCH].calls, 128);
    CHECK(work.work[MM_SEARCH].probes <= 2 * 128);
    CHECK(work.work[MM_HINT].probes <= 128);
    guest_regions_dispose(&m);
}

// total_vm and locked_vm: a tree keeps them as sums of its subtrees through every edit and
// mlockall's marks in place; a flat list sums itself. Both agree with walking the regions.
static uint64_t walked(const GuestMemory *m, unsigned locked) {
    uint64_t bytes = !locked || (m->stack.permissions & GUEST_LOCKED) ? m->stack.size : 0;
    for (const GuestRegion *r = guest_region_next(m, NULL); r; r = guest_region_next(m, r))
        if (!locked || (r->permissions & GUEST_LOCKED)) bytes += r->size;
    return bytes;
}

static void vm_sums(void) {
    GuestMemory m = empty();
    CHECK_EQ(mm_record_map(&m, 2 * PAGE, PAGE, RW | GUEST_LOCKED), 0);
    CHECK(!m.region_root);
    CHECK_EQ(guest_locked_vm(&m), PAGE);
    for (unsigned i = 0; i < 24; ++i)
        CHECK_EQ(mm_record_map(&m, (30 + i * 2) * PAGE, PAGE, RW | (i % 2 ? GUEST_LOCKED : 0)), 0);
    CHECK(m.region_root);
    CHECK_EQ(guest_total_vm(&m), walked(&m, 0));
    CHECK_EQ(guest_locked_vm(&m), walked(&m, 1));
    CHECK_EQ(mm_lock(&m, 30 * PAGE, PAGE, MM_LOCK_CURRENT, MM_LOCK_UNLIMITED), 0);
    CHECK_EQ(guest_locked_vm(&m), walked(&m, 1));
    CHECK_EQ(mm_lock(&m, 30 * PAGE, PAGE, MM_LOCK_CURRENT, guest_locked_vm(&m)), 0); // locked already
    CHECK_EQ(mm_record_unmap(&m, 31 * PAGE, 3 * PAGE), 0);
    CHECK_EQ(guest_total_vm(&m), walked(&m, 0));
    CHECK_EQ(guest_locked_vm(&m), walked(&m, 1));
    CHECK_EQ(mm_lock_all(&m, MM_LOCK_CURRENT, MM_LOCK_UNLIMITED), 0);
    CHECK_EQ(guest_locked_vm(&m), guest_total_vm(&m));
    CHECK_EQ(mm_lock_all(&m, MM_LOCK_CURRENT, guest_total_vm(&m) - 1), -LINUX_ENOMEM);
    CHECK(!mm_lock_future_ok(&m, PAGE, guest_total_vm(&m)));
    CHECK_EQ(mm_lock_all(&m, 0, MM_LOCK_UNLIMITED), 0);
    CHECK_EQ(guest_locked_vm(&m), 0);
    CHECK_EQ(guest_total_vm(&m), walked(&m, 0));
    mm_regions_release(&m);
}

// The two edges of a gap can belong to different granules. A shared
// mapping can hide multiple earlier gaps, then expose them on unmap.
static void gap_edges(void) {
    GuestMemory m = empty();
    for (unsigned i = 0; i < 24; ++i)
        CHECK_EQ(mm_record_map(&m, (30 + i * 2) * PAGE, PAGE, RW), 0);
    CHECK_EQ(mm_record_map(&m, 2 * PAGE, PAGE, RW), 0);
    CHECK_EQ(mm_record_map(&m, 5 * PAGE, PAGE, RW), 0);
    CHECK(m.region_root && !m.regions);
    const GuestRegion *last = guest_region_at(&m, m.region_count - 1);
    CHECK_EQ(mm_record_map(&m, 8 * PAGE, PAGE, RW | GUEST_SHARED), 0);
    CHECK(guest_region_at(&m, m.region_count - 1) == last);
    CHECK_EQ(mm_find_free(&m, PAGE, MM_GRANULE, PAGE), 0);
    CHECK_EQ(mm_record_unmap(&m, 8 * PAGE, PAGE), 0);
    CHECK(guest_region_at(&m, m.region_count - 1) == last);
    CHECK_EQ(mm_find_free(&m, PAGE, MM_GRANULE, PAGE), 15 * PAGE);
    CHECK_EQ(mm_find_free(&m, PAGE, 5 * PAGE, 2 * PAGE), 3 * PAGE);
    Refusals calls = {.error = -LINUX_EEXIST};
    MmPlacement r = {.arena = {6 * PAGE, 9 * PAGE}, .hint = 7 * PAGE, .size = PAGE, .alignment = PAGE};
    CHECK_EQ(mm_allocate(&m, r, refuse, &calls), -LINUX_ENOMEM);
    CHECK_EQ(calls.count, 3);
    CHECK_EQ(calls.at[0], 7 * PAGE);
    CHECK_EQ(calls.at[1], 8 * PAGE);
    CHECK_EQ(calls.at[2], 6 * PAGE);
    // Bulk flag changes can make regions outside the next edit mergeable.
    CHECK_EQ(mm_record_map(&m, 3 * PAGE, PAGE, RW | GUEST_LOCKED), 0);
    CHECK_EQ(mm_lock_all(&m, 0, MM_LOCK_UNLIMITED), 0);
    CHECK_EQ(mm_record_unmap(&m, 200 * PAGE, PAGE), 0);
    CHECK_EQ(guest_region_at(&m, 0)->size, 2 * PAGE);
    // Loader handoff materializes exactly the in-order sequence.
    CHECK(!guest_regions_reserve(&m, m.region_count - 1));
    CHECK(m.region_root && !m.regions);
    GuestRegion *flat = guest_regions_reserve(&m, m.region_count);
    CHECK(flat && !m.region_root && !m.regions_indexed);
    if (flat) {
        CHECK_EQ(flat[0].size, 2 * PAGE);
        CHECK_EQ(flat[m.region_count - 1].start.value, 76 * PAGE);
        CHECK_EQ(mm_record_unmap(&m, 200 * PAGE, PAGE), 0);
        CHECK(m.region_root && !m.regions);
        CHECK_EQ(guest_region_at(&m, m.region_count - 1)->start.value, 76 * PAGE);
    }
    guest_regions_dispose(&m);

    // An unverified loader list may split every entry at both bounds.
    m = empty();
    m.region_count = 24;
    m.regions = calloc(m.region_count, sizeof(*m.regions));
    CHECK(m.regions != NULL);
    if (!m.regions) return;
    for (size_t i = 0; i < m.region_count; ++i)
        m.regions[i] = (GuestRegion){.start = {PAGE}, .size = 3 * PAGE, .permissions = RW};
    CHECK_EQ(mm_record_protect(&m, 2 * PAGE, PAGE, GUEST_READ), 0);
    CHECK_EQ(m.region_count, 72);
    CHECK(!m.regions_indexed);
    guest_regions_dispose(&m);
}

static int refuse_shared(void *context) {
    ++*(unsigned *)context;
    return -LINUX_EIO;
}

// Compare every placement with the unordered implementation after the
// same mutations. Keep the seed fixed so failures can be replayed.
static unsigned gap_random(unsigned *state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static uint64_t fit_length(MmInterval gap, uint64_t alignment) {
    uint64_t start = (gap.low + alignment - 1) & ~(alignment - 1);
    return start < gap.low || start > gap.high ? 0 : gap.high - start;
}

// Independently validate every link, the in-order partition, balance,
// height and both maxima. The full rebuild can have a different shape.
static void check_avl(const MmGapNode *node, const MmGapNode **prev, uint64_t page) {
    if (!node) return;
    const MmGapNode *l = node->left, *r = node->right;
    check_avl(l, prev, page);
    CHECK(node->prev == *prev);
    if (*prev) {
        CHECK((*prev)->next == node);
        CHECK((*prev)->region.start.value + (*prev)->region.size <= node->region.start.value);
    }
    *prev = node;
    check_avl(r, prev, page);
    unsigned lh = l ? l->height : 0, rh = r ? r->height : 0;
    CHECK(lh <= rh + 1 && rh <= lh + 1);
    CHECK_EQ(node->height, 1 + (lh > rh ? lh : rh));
    CHECK_EQ(node->count, gap_count(l) + 1 + gap_count(r));
    const MmGapNode *a_gap = l ? l->holes : NULL, *b_gap = r ? r->holes : NULL;
    if (node->gap.high > node->gap.low || (a_gap && b_gap)) CHECK(node->holes == node);
    else CHECK(node->holes == (a_gap ? a_gap : b_gap));
    uint64_t a = fit_length(node->gap, page), b = fit_length(node->gap, MM_GRANULE);
    if (l && l->max_page > a) a = l->max_page;
    if (l && l->max_granule > b) b = l->max_granule;
    if (r && r->max_page > a) a = r->max_page;
    if (r && r->max_granule > b) b = r->max_granule;
    CHECK_EQ(node->max_page, a);
    CHECK_EQ(node->max_granule, b);
}

static void indexed_placement(uint64_t page) {
    GuestMemory memory = {.page_size = page};
    unsigned seed = 0x32453a;
    for (unsigned i = 0; i < 96; ++i)
        CHECK_EQ(mm_record_map(&memory, (i * 5 + 1) * page, page, RW), 0);
    for (unsigned step = 0; step < 400; ++step) {
        uint64_t start = (1 + gap_random(&seed) % 500) * page;
        uint64_t length = (1 + gap_random(&seed) % 8) * page;
        switch (gap_random(&seed) % 5) {
        case 0: CHECK_EQ(mm_record_unmap(&memory, start, length), 0); break;
        case 1: CHECK_EQ(mm_record_protect(&memory, start, length, GUEST_READ), 0); break;
        case 2: CHECK_EQ(mm_record_map(&memory, start, length, RW | GUEST_SHARED), 0); break;
        default: CHECK_EQ(mm_record_map(&memory, start, length, RW), 0); break;
        }
        // Force a full rebuild from just the visible VMAs. Compare even
        // those gaps the random requests never reach.
        GuestMemory rebuilt = {.page_size = page, .region_count = memory.region_count};
        size_t bytes = memory.region_count * sizeof(*memory.regions);
        rebuilt.regions = malloc(bytes);
        CHECK(rebuilt.regions != NULL);
        if (!rebuilt.regions) break;
        guest_regions_copy(&memory, rebuilt.regions);
        CHECK_EQ(mm_record_unmap(&rebuilt, 513 * page, page), 0);
        const MmGapNode *prev = NULL;
        check_avl(memory.region_root, &prev, page);
        CHECK(prev && !prev->next);
        CHECK_EQ(gap_count(memory.region_root), memory.region_count);
        CHECK_EQ(memory.region_tail, rebuilt.region_tail);
        CHECK_EQ(memory.region_count, rebuilt.region_count);
        for (size_t i = 0; i < memory.region_count; ++i) {
            const MmGapNode *a = gap_at(memory.region_root, i), *b = gap_at(rebuilt.region_root, i);
            CHECK(a && b);
            if (!a || !b) break;
            CHECK_EQ(a->gap.low, b->gap.low);
            CHECK_EQ(a->gap.high, b->gap.high);
        }
        guest_regions_dispose(&rebuilt);
        memory.stack = (GuestRegion){.start = {(1 + gap_random(&seed) % 500) * page},
                                    .size = 5 * page, .permissions = step % 3 ? RW : GUEST_SHARED};
        GuestMemory linear = memory;
        linear.regions_indexed = 0;
        for (unsigned j = 0; j < 16; ++j) {
            uint64_t low = (1 + gap_random(&seed) % 485) * page;
            uint64_t high = low + 1 + gap_random(&seed) % (512 * page - low);
            uint64_t size = 1 + gap_random(&seed) % (10 * page);
            uint64_t align = j % 3 ? page << (j % 6) : MM_GRANULE;
            MmPlacement request = {.arena = {low, high}, .size = size, .alignment = align,
                                   .hint = gap_random(&seed) % (512 * page),
                                   .lead = (gap_random(&seed) % (align / page)) * page};
            if (j & 1) request.hints = (MmInterval){page, 512 * page};
            CHECK_EQ(mm_find_free(&memory, low, high, size), mm_find_free(&linear, low, high, size));
            CHECK_EQ(mm_allocate(&memory, request, NULL, NULL), mm_allocate(&linear, request, NULL, NULL));
        }
    }
    // Failed host replacement must leave the old index and layout live.
    unsigned calls = 0;
    const MmGapNode *tree = memory.region_root;
    CHECK_EQ(mm_replace_shared_object(&memory, page, 510 * page, RW, (KernelObjectId){0},
                                      refuse_shared, &calls), -LINUX_EIO);
    CHECK_EQ(calls, 1);
    CHECK(tree == memory.region_root);
    memory.stack.size = 0;
    CHECK_EQ(mm_record_map(&memory, UINT64_MAX - page, page, GUEST_SHARED), 0);
    CHECK_EQ(mm_find_free(&memory, UINT64_MAX - MM_GRANULE + 1, UINT64_MAX, page), 0);
    CHECK_EQ(mm_record_unmap(&memory, 0, UINT64_MAX), 0);
    CHECK(memory.region_root == NULL);
    guest_regions_dispose(&memory);
}


static void mapping_close(void *context) { ++*(unsigned *)context; }

static void mapping_lifetime(void) {
    static GuestFdTable table;
    static const KernelFileOps ops = {.close = mapping_close};
    unsigned closed = 0, calls = 0;
    GuestFdResource resource = {.ops = &ops, .metadata = &closed};
    GuestFileDescription *first = guest_file_create(&table, resource);
    GuestFileDescription *second = guest_file_create(&table, resource);
    CHECK(first && second);
    GuestMemory memory = empty();
    CHECK_EQ(mm_record_map(&memory, PAGE, 4 * PAGE, RW), 0);
    GuestMapping mapping = {.file = first, .ino = 17, .dev = 3, .offset = PAGE};
    CHECK_EQ(mm_record_mapping(&memory, PAGE, 3 * PAGE, mapping), 0);
    guest_file_release(first);
    mapping.file = second;
    mapping.offset = 4 * PAGE;
    CHECK_EQ(mm_record_mapping(&memory, 4 * PAGE, PAGE, mapping), 0);
    guest_file_release(second);
    // Separate opens of the same inode must not merge, even at consecutive offsets.
    CHECK_EQ(memory.region_count, 2);
    CHECK_EQ(mm_record_protect(&memory, 2 * PAGE, PAGE, RX), 0);
    CHECK_EQ(memory.region_count, 4);
    CHECK_EQ(mm_replace_private(&memory, PAGE, 4 * PAGE, RW, refuse_shared, &calls), -LINUX_EIO);
    CHECK_EQ(calls, 1);
    CHECK_EQ(closed, 0);
    CHECK_EQ(guest_region_at(&memory, 2)->mapping.offset, 3 * PAGE);
    CHECK_EQ(mm_record_protect(&memory, 2 * PAGE, PAGE, RW), 0);
    CHECK_EQ(memory.region_count, 2);
    CHECK_EQ(mm_record_unmap(&memory, PAGE, 3 * PAGE), 0);
    CHECK_EQ(closed, 1);
    mm_regions_release(&memory);
    CHECK_EQ(closed, 2);
}

// mremap growing a private file mapping (mm_remap, fill_grown): the grown part reads the file on,
// read here where the host grew a copy of the bytes (zeroes) and left alone where its move goes on in
// the file (MmHost.move_grows_files, GUEST_FILE_PAGES); and when filling it fails, the mapping is where
// and what it was, as Linux leaves it when its mremap fails. The memory is a buffer as fork_copy's.
enum { GROWN_PAGES = 6 };
static unsigned char grown_file[GROWN_PAGES * PAGE + 100]; // page 3 all zero; 100 bytes of a last page
static unsigned grown_preads, grown_refused;
static int refuse_writable;

static int64_t grown_pread(void *obj, void *buf, size_t len, int64_t offset) {
    (void)obj;
    ++grown_preads;
    if ((uint64_t)offset >= sizeof(grown_file)) return 0;
    size_t left = sizeof(grown_file) - (size_t)offset;
    if (len > left) len = left;
    memcpy(buf, grown_file + offset, len);
    return (int64_t)len;
}
static unsigned char *grown_at(const MmSpace *space, uint64_t address) {
    return space->memory->fixed_backing + (address - space->memory->fixed_start);
}
// A copy of the source's bytes, or the file's pages where there are no bytes (a host file).
static int grown_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                     const MmSource *source, uint64_t offset) {
    (void)access, (void)flags;
    memset(grown_at(space, start), 0, (size_t)size);
    if (source && offset < sizeof(grown_file)) {
        uint64_t left = sizeof(grown_file) - offset;
        memcpy(grown_at(space, start), grown_file + offset, (size_t)(left < size ? left : size));
    }
    return 0;
}
static int grown_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    if (refuse_writable && (access & GUEST_WRITE)) return ++grown_refused, -LINUX_ENOMEM;
    return fake_change(space, start, size);
}
// A move that leaves nothing where the mapping was (0xee here), its growth zero: a copy's.
static int grown_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                      unsigned flags) {
    uint64_t kept = old_size < new_size ? old_size : new_size;
    memmove(grown_at(space, to), grown_at(space, old), (size_t)kept);
    if (new_size > kept) memset(grown_at(space, to + kept), 0, (size_t)(new_size - kept));
    if (to != old) memset(grown_at(space, old), flags & MM_KEEP_OLD ? 0 : 0xee, (size_t)old_size);
    return 0;
}
static const MmHost grown_host = {.map = grown_map, .unmap = fake_change, .protect = grown_protect,
                                  .advise = fake_advise, .move = grown_move};

static int same_as_file(const MmSpace *space, uint64_t start, uint64_t offset, uint64_t size) {
    for (uint64_t i = 0; i < size; ++i) {
        unsigned char want = offset + i < sizeof(grown_file) ? grown_file[offset + i] : 0;
        if (grown_at(space, start)[i] != want) return 0;
    }
    return 1;
}

static void grown_files(void) {
    static unsigned char bytes[FORK_PAGES * PAGE];
    static GuestFdTable table;
    static const KernelFileOps ops = {.pread = grown_pread};
    for (size_t i = 0; i < sizeof(grown_file); ++i) grown_file[i] = i / PAGE == 3 ? 0 : (unsigned char)('a' + i / PAGE);
    GuestFileDescription *description = guest_file_create(&table, (GuestFdResource){.ops = &ops});
    CHECK(description != NULL);
    GuestMemory memory = {.page_size = PAGE, .fixed_start = FORK_BASE, .fixed_end = FORK_BASE + FORK_PAGES * PAGE,
                          .fixed_backing = bytes};
    MmSpace space = {.memory = &memory, .low = FORK_BASE, .high = FORK_BASE + FORK_PAGES * PAGE, .host = &grown_host};
    MmSource copy = {.host_file = -1, .contents = grown_file, .length = sizeof(grown_file),
                     .mapping = {.file = description}};
    const uint64_t PROT_R = 1, PRIVATE_FIXED = 0x12, MAYMOVE = LINUX_MREMAP_MAYMOVE, FIXED_MOVE = MAYMOVE | LINUX_MREMAP_FIXED;
    uint64_t map[6] = {FORK_BASE, 2 * PAGE, PROT_R, PRIVATE_FIXED, 3, 0};

    // A copy of the bytes grown in place: the file's pages on, written (page 3, zero, is not), the
    // last one the file's 100 bytes and zeroes; the mapping still allows reading alone.
    CHECK_EQ(mm_map(&space, map, &copy), (int64_t)FORK_BASE);
    CHECK_EQ(permissions_at(&memory, FORK_BASE), GUEST_READ);
    uint64_t grow[6] = {FORK_BASE, 2 * PAGE, 7 * PAGE, 0, 0, 0};
    CHECK_EQ(mm_remap(&space, grow), (int64_t)FORK_BASE);
    CHECK(same_as_file(&space, FORK_BASE, 0, 7 * PAGE));
    CHECK(grown_preads > 0);
    CHECK_EQ(permissions_at(&memory, FORK_BASE + 6 * PAGE), GUEST_READ);
    CHECK_EQ(mm_unmap(&space, FORK_BASE, 7 * PAGE), 0);

    // Moved and grown (MREMAP_FIXED): the old part travels, the rest is the file's.
    CHECK_EQ(mm_map(&space, map, &copy), (int64_t)FORK_BASE);
    grown_at(&space, FORK_BASE)[5] = 'W'; // a byte the process wrote, kept
    uint64_t move[6] = {FORK_BASE, 2 * PAGE, 4 * PAGE, FIXED_MOVE, FORK_BASE + 8 * PAGE, 0};
    CHECK_EQ(mm_remap(&space, move), (int64_t)(FORK_BASE + 8 * PAGE));
    CHECK_EQ(grown_at(&space, FORK_BASE + 8 * PAGE)[5], 'W');
    CHECK(same_as_file(&space, FORK_BASE + 10 * PAGE, 2 * PAGE, 2 * PAGE));
    CHECK_EQ(permissions_at(&memory, FORK_BASE), 0u);
    CHECK_EQ(mm_unmap(&space, FORK_BASE + 8 * PAGE, 4 * PAGE), 0);

    // The host refuses to make the grown part writable: the mremap fails and leaves the mapping where
    // and what it was, in place (no move is tried instead) and moved (it moves back, the target of
    // MREMAP_FIXED unmapped).
    CHECK_EQ(mm_map(&space, map, &copy), (int64_t)FORK_BASE);
    grown_at(&space, FORK_BASE)[5] = 'W';
    refuse_writable = 1;
    uint64_t grow_or_move[6] = {FORK_BASE, 2 * PAGE, 4 * PAGE, MAYMOVE, 0, 0};
    CHECK_EQ(mm_remap(&space, grow_or_move), -LINUX_ENOMEM);
    CHECK_EQ(memory.region_count, 1);
    CHECK_EQ(permissions_at(&memory, FORK_BASE + PAGE), GUEST_READ);
    CHECK_EQ(permissions_at(&memory, FORK_BASE + 2 * PAGE), 0u);
    uint64_t anonymous[6] = {FORK_BASE + 8 * PAGE, PAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED, (uint64_t)-1, 0};
    CHECK_EQ(mm_map(&space, anonymous, NULL), (int64_t)(FORK_BASE + 8 * PAGE)); // the target's: replaced
    unsigned refused = grown_refused;
    CHECK_EQ(mm_remap(&space, move), -LINUX_ENOMEM);
    CHECK(grown_refused > refused);
    CHECK_EQ(memory.region_count, 1);
    const GuestRegion *region = region_at(&memory, FORK_BASE);
    CHECK(region && region->size == 2 * PAGE && region->permissions == GUEST_READ && region->mapping.file == description);
    CHECK_EQ(grown_at(&space, FORK_BASE)[5], 'W');
    CHECK(same_as_file(&space, FORK_BASE + PAGE, PAGE, PAGE));
    CHECK_EQ(permissions_at(&memory, FORK_BASE + 8 * PAGE), 0u);
    refuse_writable = 0;
    CHECK_EQ(mm_remap(&space, move), (int64_t)(FORK_BASE + 8 * PAGE)); // and then it can
    CHECK(same_as_file(&space, FORK_BASE + 10 * PAGE, 2 * PAGE, 2 * PAGE));
    CHECK_EQ(mm_unmap(&space, FORK_BASE + 8 * PAGE, 4 * PAGE), 0);

    // A host whose move goes on in the file maps a host file itself: the region says so, and its
    // growth reads nothing; a copy of the bytes on that host is read as before.
    MmHost in_file = grown_host;
    in_file.move_grows_files = 1;
    space.host = &in_file;
    MmSource host_file = {.host_file = 9, .mapping = {.file = description}};
    CHECK_EQ(mm_map(&space, map, &host_file), (int64_t)FORK_BASE);
    CHECK_EQ(permissions_at(&memory, FORK_BASE), GUEST_READ | GUEST_FILE_PAGES);
    grown_preads = 0;
    CHECK_EQ(mm_remap(&space, grow), (int64_t)FORK_BASE);
    CHECK_EQ(grown_preads, 0u);
    CHECK_EQ(permissions_at(&memory, FORK_BASE + 6 * PAGE), GUEST_READ | GUEST_FILE_PAGES);
    CHECK_EQ(memory.region_count, 1);
    CHECK_EQ(mm_unmap(&space, FORK_BASE, 7 * PAGE), 0);
    CHECK_EQ(mm_map(&space, map, &copy), (int64_t)FORK_BASE);
    CHECK_EQ(permissions_at(&memory, FORK_BASE), GUEST_READ);
    CHECK_EQ(mm_remap(&space, grow), (int64_t)FORK_BASE);
    CHECK(grown_preads > 0);
    CHECK(same_as_file(&space, FORK_BASE, 0, 7 * PAGE));
    mm_regions_release(&memory);
    guest_file_release(description);
}

static void shared_library_hints(void) {
    enum { PROT_NONE = 0, PROT_R = 1, PROT_RX = 5, PRIV_FILE = 0x02 };
    // Minimal 64-bit little-endian ELF ET_DYN (e_type == 3 at bytes 16..17) headers.
    static const unsigned char elf_et_dyn_le[64] = {
        0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        3, 0, 0x3e, 0
    };
    static const unsigned char elf_et_exec_le[64] = {
        0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        2, 0, 0x3e, 0
    };
    static const unsigned char plain_text[64] = "ordinary read-only data file, not an ELF shared object";

    const uint64_t band_low = UINT64_C(0x180000000000), band_high = UINT64_C(0x380000000000);
    GuestMemory mem1 = empty(), mem2 = empty(), mem3 = empty();
    MmSpace proc1 = {.memory = &mem1, .low = MM_ARENA, .high = MM_ARENA_END,
                     .lib_hint_low = band_low, .lib_hint_high = band_high, .host = &fake_host};
    MmSpace proc2 = {.memory = &mem2, .low = MM_ARENA, .high = MM_ARENA_END,
                     .lib_hint_low = band_low, .lib_hint_high = band_high, .host = &fake_host};
    MmSpace proc3 = {.memory = &mem3, .low = MM_ARENA, .high = MM_ARENA_END,
                     .lib_hint_low = band_low, .lib_hint_high = band_high, .host = &fake_host};

    MmSource lib_a = {.host_file = -1, .contents = elf_et_dyn_le, .length = sizeof(elf_et_dyn_le),
                      .mapping = {.dev = 41, .ino = 10001, .offset = 0}};
    MmSource lib_b = {.host_file = -1, .contents = elf_et_dyn_le, .length = sizeof(elf_et_dyn_le),
                      .mapping = {.dev = 41, .ino = 20002, .offset = 0}};
    MmSource data_f = {.host_file = -1, .contents = plain_text, .length = sizeof(plain_text),
                       .mapping = {.dev = 41, .ino = 30003, .offset = 0}};
    MmSource exec_f = {.host_file = -1, .contents = elf_et_exec_le, .length = sizeof(elf_et_exec_le),
                       .mapping = {.dev = 41, .ino = 40004, .offset = 0}};

    // Process 1 loads lib_a (-z separate-code PROT_READ reservation at offset 0), allocates
    // anonymous memory, then loads lib_b.
    uint64_t map_ro_a[6] = {0, 16 * PAGE, PROT_R, PRIV_FILE, 3, 0};
    uint64_t map_anon[6] = {0, 64 * PAGE, PROT_RW, ANONYMOUS_PRIVATE, 0, 0};
    uint64_t map_ro_b[6] = {0, 24 * PAGE, PROT_R, PRIV_FILE, 4, 0};
    int64_t a1 = mm_map(&proc1, map_ro_a, &lib_a);
    CHECK(a1 >= (int64_t)band_low && (uint64_t)a1 + 16 * PAGE <= band_high);
    CHECK_EQ((uint64_t)a1 & ((UINT64_C(2) << 20) - 1), 0);
    CHECK_EQ(mm_map(&proc1, map_anon, NULL), MM_ARENA_END - 64 * PAGE);
    int64_t b1 = mm_map(&proc1, map_ro_b, &lib_b);
    CHECK(b1 >= (int64_t)band_low && (uint64_t)b1 + 24 * PAGE <= band_high);
    CHECK_EQ((uint64_t)b1 & ((UINT64_C(2) << 20) - 1), 0);
    CHECK(a1 != b1);

    // Process 2 loads lib_b FIRST (via PROT_RX) and lib_a SECOND (via glibc-style PROT_NONE span
    // reservation): both land at the exact same guest addresses as in Process 1!
    uint64_t map_rx_b[6] = {0, 24 * PAGE, PROT_RX, PRIV_FILE, 4, 0};
    uint64_t map_none_a[6] = {0, 16 * PAGE, PROT_NONE, PRIV_FILE, 3, 0};
    CHECK_EQ(mm_map(&proc2, map_rx_b, &lib_b), b1);
    CHECK_EQ(mm_map(&proc2, map_none_a, &lib_a), a1);

    // Non-ET_DYN read-only data files (and ET_EXEC read-only inspections) keep standard top-down placement.
    uint64_t map_data[6] = {0, 4 * PAGE, PROT_R, PRIV_FILE, 5, 0};
    CHECK_EQ(mm_map(&proc2, map_data, &data_f), MM_ARENA_END - 4 * PAGE);
    CHECK_EQ(mm_map(&proc2, map_data, &exec_f), MM_ARENA_END - 8 * PAGE);

    // Collision fallback: when lib_b's preferred slot is already occupied, mm_map transparently
    // falls back to top-down arena placement.
    uint64_t occupy[6] = {(uint64_t)b1, PAGE, PROT_RW, ANONYMOUS_PRIVATE | FIXED | NOREPLACE, 0, 0};
    CHECK_EQ(mm_map(&proc3, occupy, NULL), b1);
    CHECK_EQ(mm_map(&proc3, map_ro_b, &lib_b), MM_ARENA_END - 24 * PAGE);

    guest_regions_dispose(&mem1);
    guest_regions_dispose(&mem2);
    guest_regions_dispose(&mem3);
}

int main(void) {
    mapping_lifetime();
    grown_files();
    region_queries();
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
    guest_regions_dispose(&joined);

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
    search.stack = (GuestRegion){.start = {0xe0000}, .size = 0x10000, .permissions = RW};
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0xe0000 - 2 * PAGE);
    // A gap too small for the request is skipped.
    CHECK_EQ(mm_record_map(&search, 0xd0000, 0xf000, RW), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, 2 * PAGE), 0xd0000 - 2 * PAGE);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x100000, PAGE), 0xdf000);
    // Nothing fits below `low`.
    CHECK_EQ(mm_find_free(&search, 0xcf000, 0x100000, 2 * PAGE), 0);
    CHECK_EQ(mm_find_free(&search, 0x10000, 0x20000, 0x20000), 0);

    guest_regions_dispose(&memory);
    guest_regions_dispose(&search);
    fragmented_search();
    placement_bitmap();
    placement_bounds();
    placement_growth();
    indexed_regions();
    external_regions();
    dense_search();
    vm_sums();
    gap_edges();
    indexed_placement(4096);
    indexed_placement(16384);
    indexed_placement(65536);
    system_calls();
    advise_discarding();
    shared_window();
    layout();
    abi_page_sizes();
    large_guest_pages();
    pages_touched();
    fork_copy();
    file_mappings();
    indexed_files();
    shared_library_hints();
    return check_result();
}
