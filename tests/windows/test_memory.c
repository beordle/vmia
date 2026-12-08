// The guest's memory beside the worker's on Windows (host/win32/memory.c, core/mm/mm.h): below
// and above the arena the worker has memory of its own (its heaps and stacks, the system DLLs),
// and the guest maps only where the worker has nothing. A MAP_FIXED over the worker's memory fails
// with ENOMEM and leaves it as it was, an munmap across it unmaps the guest's mapping alone, and a
// hint above the arena is taken where it is free. Runs on Windows, or under Wine
// (tests/windows/run.sh).

#include "../core/check.h"
#include "linux_errno.h"
#include "core/mm/mm.h"
#include "host/win32/memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>

enum { PAGE = 4096, UNIT = 0x10000, PROT_RW = 3, GUEST_MAP_PRIVATE_ANONYMOUS = 0x22, GUEST_MAP_FIXED = 0x10, GUEST_MAP_NOREPLACE = 0x100000 };

static GuestMemory memory = {.page_size = PAGE};
static WindowsAllocation *allocations;

static int64_t map(uint64_t address, uint64_t size, uint64_t flags) {
    const uint64_t args[6] = {address, size, PROT_RW, flags, (uint64_t)-1, 0};
    return windows_mmap(&memory, &allocations, args);
}

// Free address space below the arena, `units` allocation units of it, from 4 GiB up.
static uint64_t free_below_arena(size_t units) {
    for (uint64_t at = UINT64_C(0x100000000); at < MM_ARENA; at += UINT64_C(0x40000000)) {
        void *probe = VirtualAlloc((void *)(uintptr_t)at, units * UNIT, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) continue;
        VirtualFree(probe, 0, MEM_RELEASE);
        return at;
    }
    CHECK(!"no free address space below the arena");
    return 0;
}

// The worker's own memory, private, committed and holding its data: a MAP_FIXED over it is
// refused and an munmap across it takes nothing of it.
static void worker_memory_kept(unsigned char *own) {
    CHECK(own != NULL);
    if (!own) return;
    memset(own, 0x5a, UNIT);
    uint64_t at = (uint64_t)(uintptr_t)own;
    CHECK(at < MM_ARENA || at >= MM_ARENA_END);
    CHECK_EQ(map(at, PAGE, GUEST_MAP_PRIVATE_ANONYMOUS | GUEST_MAP_FIXED), -LINUX_ENOMEM);
    CHECK_EQ(map(at, PAGE, GUEST_MAP_PRIVATE_ANONYMOUS | GUEST_MAP_NOREPLACE), -LINUX_EEXIST);
    CHECK_EQ(windows_munmap(&memory, &allocations, at, UNIT), 0);
    MEMORY_BASIC_INFORMATION info;
    CHECK(VirtualQuery(own, &info, sizeof(info)) && info.State == MEM_COMMIT);
    CHECK_EQ(own[0], 0x5a);
    CHECK_EQ(own[UNIT - 1], 0x5a);
    VirtualFree(own, 0, MEM_RELEASE);
}

int main(void) {
    // Where Windows puts the worker's memory (below the arena; Wine, above it), and below the arena.
    worker_memory_kept(VirtualAlloc(NULL, UNIT, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    worker_memory_kept(VirtualAlloc((void *)(uintptr_t)free_below_arena(1), UNIT, MEM_RESERVE | MEM_COMMIT,
                                    PAGE_READWRITE));

    // A MAP_FIXED where the worker has nothing maps, and later ones in the rest of its unit too.
    uint64_t free_at = free_below_arena(2);
    CHECK_EQ(map(free_at, PAGE, GUEST_MAP_PRIVATE_ANONYMOUS | GUEST_MAP_FIXED), (int64_t)free_at);
    CHECK_EQ(map(free_at + 4 * PAGE, PAGE, GUEST_MAP_PRIVATE_ANONYMOUS | GUEST_MAP_FIXED),
             (int64_t)(free_at + 4 * PAGE));
    *(volatile unsigned char *)(uintptr_t)free_at = 1;
    // Over its own mapping: replaced.
    CHECK_EQ(map(free_at, PAGE, GUEST_MAP_PRIVATE_ANONYMOUS | GUEST_MAP_FIXED), (int64_t)free_at);
    CHECK_EQ(*(volatile unsigned char *)(uintptr_t)free_at, 0);
    CHECK_EQ(windows_munmap(&memory, &allocations, free_at, 2 * UNIT), 0);
    MEMORY_BASIC_INFORMATION info;
    CHECK(VirtualQuery((void *)(uintptr_t)free_at, &info, sizeof(info)) && info.State == MEM_FREE);

    // Above the arena: a free hint is taken, and the memory there is the guest's.
    uint64_t want = UINT64_C(0x6ffff0000000);
    CHECK_EQ(map(want, UNIT, GUEST_MAP_PRIVATE_ANONYMOUS), (int64_t)want);
    ((volatile unsigned char *)(uintptr_t)want)[UNIT - 1] = 7;
    CHECK_EQ(windows_munmap(&memory, &allocations, want, UNIT), 0);
    // A hint below the arena is not taken: the mapping goes where the layout puts it.
    int64_t placed = map(free_below_arena(1), PAGE, GUEST_MAP_PRIVATE_ANONYMOUS);
    CHECK(placed >= (int64_t)MM_ARENA && placed < (int64_t)MM_ARENA_END);

    windows_release_allocations(&memory, allocations);
    return check_result();
}
