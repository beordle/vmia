// The guest's memory in a guest window on Windows (host/win32/window_memory.h, host/win32/memory.c),
// for test_window_linear.c and test_window_chunked.c, one window per process: anonymous mappings
// placed in the window's arena and at fixed addresses, read and written at their host addresses
// (guest_memory_data), protected, unmapped in part and whole, moved, shared; the loader's memory
// (windows_guest_alloc); and the window's address space never free on the host while the guest
// has nothing there (it is the window's placeholders), so that nothing else of the host's lands
// in it. Then a fork into a second window of the same process (core/mm/mm.h, mm_fork_copy, which
// a host process that runs several guest processes forks with): private memory copied, shared
// memory the same in both, and the second window, kept for the next process, given back whole. Runs on Windows, or under Wine
// (tests/windows/run.sh).

#include "../core/check.h"
#include "errno_map.h"
#include "core/mm/mm.h"
#include "host/win32/memory.h"
#include "host/win32/window_memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE = 4096, UNIT = 0x10000, PROT_R = 1, PROT_RW = 3,
    MAP_SHARED_ANONYMOUS = 0x21, MAP_PRIVATE_ANONYMOUS = 0x22, MAP_FIXED_ = 0x10, MAP_NOREPLACE = 0x100000,
};

static WindowsWindow window;
static GuestMemory memory = {.page_size = PAGE};
static WindowsAllocation *allocations;

static int64_t map(uint64_t address, uint64_t size, uint64_t protection, uint64_t flags) {
    const uint64_t args[6] = {address, size, protection, flags, (uint64_t)-1, 0};
    return windows_mmap(&memory, &allocations, args);
}

static unsigned char *host(uint64_t guest) { return guest_memory_data(&memory, guest); }

static MEMORY_BASIC_INFORMATION query(uint64_t guest) {
    MEMORY_BASIC_INFORMATION info = {0};
    CHECK(VirtualQuery(host(guest), &info, sizeof(info)) != 0);
    return info;
}

// What the guest unmapped is the window's still: reserved, never free.
static void window_kept(uint64_t guest) {
    MEMORY_BASIC_INFORMATION info = query(guest);
    CHECK_EQ(info.State, MEM_RESERVE);
}

// A fork into a second window: the child's memory is the parent's copy, but for shared memory,
// which is the same; the parent's own is untouched by the child's writes; the second window goes
// whole, and its address space with it.
static void fork_cases(const WindowSetting *setting, int chunked) {
    int64_t private = map(0, 2 * UNIT, PROT_RW, MAP_PRIVATE_ANONYMOUS);
    int64_t shared = map(0, UNIT, PROT_RW, MAP_SHARED_ANONYMOUS);
    CHECK(private > 0 && shared > 0);
    if (private <= 0 || shared <= 0) return;
    host((uint64_t)private)[1] = 1;
    host((uint64_t)private + UNIT)[0] = 2; // the page between is never touched
    host((uint64_t)shared)[3] = 3;

    WindowsWindow other = {0};
    WindowsAllocation *other_allocations = NULL;
    CHECK(windows_window_open(&other, setting) == NULL);
    GuestMemory child = {.page_size = PAGE, .window = windows_window_view(&other)};
    CHECK(child.window != NULL);
    if (!child.window) return;
    CHECK(chunked || child.window->base != memory.window->base);
    MmSpace from = windows_memory_space(&memory, &allocations), to = windows_memory_space(&child, &other_allocations);
    CHECK_EQ(mm_fork_copy(&to, &from), 0);
    unsigned char *copy = guest_memory_data(&child, (uint64_t)private);
    CHECK(copy != host((uint64_t)private));
    CHECK_EQ(copy[1], 1);
    CHECK_EQ(copy[UNIT], 2);
    copy[1] = 4;
    CHECK_EQ(host((uint64_t)private)[1], 1);
    unsigned char *seen = guest_memory_data(&child, (uint64_t)shared);
    CHECK_EQ(seen[3], 3);
    seen[3] = 5;
    CHECK_EQ(host((uint64_t)shared)[3], 5);
    CHECK_EQ(windows_munmap(&child, &other_allocations, (uint64_t)shared, UNIT), 0);
    CHECK_EQ(host((uint64_t)shared)[3], 5);

    uintptr_t base = child.window->base;
    size_t size = (size_t)child.window->size;
    windows_release_allocations(&child, other_allocations);
    guest_regions_dispose(&child);
    windows_window_close(&other);
    guest_window_drop_kept(); // the window core kept for the next process goes too
    MEMORY_BASIC_INFORMATION info = {0};
    if (base) // a linear window's reservation (a chunked one's slots are where its tables said)
        CHECK(VirtualQuery((void *)base, &info, sizeof(info)) && info.State == MEM_FREE &&
              (uintptr_t)info.BaseAddress + info.RegionSize >= base + size);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)private, 2 * UNIT), 0);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)shared, UNIT), 0);
}

// `text` is the window as --debug window names it (core/instance/window_setting.h).
static int run_window_cases(const char *text, int chunked) {
    WindowSetting parsed;
    const char *failure = window_setting_parse(text, NULL, &parsed);
    CHECK(failure == NULL);
    if (failure) return check_result();
    const WindowSetting *setting = &parsed;
    failure = windows_window_open(&window, setting);
    CHECK(failure == NULL);
    if (failure) return check_result();
    memory.window = windows_window_view(&window);
    CHECK(memory.window != NULL);
    CHECK_EQ(guest_window_chunked(memory.window), chunked);
    MmSpace space = windows_memory_space(&memory, &allocations);

    // Placed in the window's arena, where the layout puts it: zero, writable, its host address
    // the window's.
    int64_t placed = map(0, 3 * UNIT, PROT_RW, MAP_PRIVATE_ANONYMOUS);
    CHECK(placed > 0 && (uint64_t)placed >= space.low && (uint64_t)placed < (space.arena_end ? space.arena_end : space.high));
    CHECK(guest_window_holds(memory.window, (uintptr_t)host((uint64_t)placed)));
    CHECK_EQ(host((uint64_t)placed)[5], 0);
    memset(host((uint64_t)placed), 0x11, 3 * UNIT);

    // Read-only, then a hole in the middle: the rest keeps its bytes, and the hole is the window's.
    CHECK_EQ(windows_mprotect(&memory, &allocations, (uint64_t)placed, UNIT, PROT_R), 0);
    CHECK_EQ(query((uint64_t)placed).Protect, PAGE_READONLY);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)placed + UNIT, UNIT), 0);
    window_kept((uint64_t)placed + UNIT);
    CHECK_EQ(host((uint64_t)placed)[0], 0x11);
    CHECK_EQ(host((uint64_t)placed + 2 * UNIT)[UNIT - 1], 0x11);
    // Mapped again there: fresh pages.
    CHECK_EQ(map((uint64_t)placed + UNIT, UNIT, PROT_RW, MAP_PRIVATE_ANONYMOUS | MAP_FIXED_), placed + UNIT);
    CHECK_EQ(host((uint64_t)placed + UNIT)[0], 0);
    CHECK_EQ(map((uint64_t)placed, PAGE, PROT_RW, MAP_PRIVATE_ANONYMOUS | MAP_NOREPLACE), -LINUX_EEXIST);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)placed, 3 * UNIT), 0);
    window_kept((uint64_t)placed);
    window_kept((uint64_t)placed + 2 * UNIT);

    // A fixed address low in the window, as a fixed-address program's, part of a granule.
    uint64_t fixed = 0x400000;
    CHECK_EQ(map(fixed, PAGE, PROT_RW, MAP_PRIVATE_ANONYMOUS | MAP_FIXED_), (int64_t)fixed);
    CHECK_EQ(map(fixed + 2 * PAGE, PAGE, PROT_RW, MAP_PRIVATE_ANONYMOUS | MAP_FIXED_), (int64_t)(fixed + 2 * PAGE));
    host(fixed)[0] = 1;
    host(fixed + 2 * PAGE)[0] = 2;
    CHECK_EQ(windows_munmap(&memory, &allocations, fixed, PAGE), 0);
    CHECK_EQ(host(fixed + 2 * PAGE)[0], 2);
    CHECK_EQ(windows_munmap(&memory, &allocations, fixed + 2 * PAGE, PAGE), 0);
    window_kept(fixed);

    // Shared anonymous memory: a view, in the window.
    int64_t shared = map(0, 2 * UNIT, PROT_RW, MAP_SHARED_ANONYMOUS);
    CHECK(shared > 0);
    host((uint64_t)shared)[7] = 9;
    CHECK_EQ(query((uint64_t)shared).Type, MEM_MAPPED);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)shared + UNIT, UNIT), 0);
    CHECK_EQ(host((uint64_t)shared)[7], 9);
    window_kept((uint64_t)shared + UNIT);
    CHECK_EQ(windows_munmap(&memory, &allocations, (uint64_t)shared, UNIT), 0);
    window_kept((uint64_t)shared);

    // mremap moves (core copies, piece by piece).
    int64_t grown = map(0, UNIT, PROT_RW, MAP_PRIVATE_ANONYMOUS);
    CHECK(grown > 0);
    host((uint64_t)grown)[100] = 42;
    const uint64_t remap[6] = {(uint64_t)grown, UNIT, 64 * UNIT, 1 /* MREMAP_MAYMOVE */, 0, 0};
    int64_t moved = windows_mremap(&memory, &allocations, remap);
    CHECK(moved > 0);
    if (moved > 0) CHECK_EQ(host((uint64_t)moved)[100], 42);

    // Beyond the arena: a linear window has no room; a chunked one gives the chunk a slot.
    uint64_t high = UINT64_C(0x7f0000000000);
    int64_t beyond = map(high, 2 * UNIT, PROT_RW, MAP_PRIVATE_ANONYMOUS | MAP_FIXED_);
    if (chunked) {
        CHECK_EQ(beyond, (int64_t)high);
        host(high)[0] = 3;
        host(high + 2 * UNIT - 1)[0] = 4;
        CHECK_EQ(host(high)[0], 3);
        CHECK_EQ(windows_munmap(&memory, &allocations, high, 2 * UNIT), 0);
        window_kept(high);
    } else {
        CHECK(beyond < 0);
    }

    // The loader's memory: in the window, at a guest address, kept apart from the image's lists.
    unsigned char *stack = windows_guest_alloc(&memory, 0, 4 * UNIT, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(stack != NULL);
    if (stack) {
        host((uintptr_t)stack)[4 * UNIT - 1] = 5;
        CHECK(guest_window_holds(memory.window, (uintptr_t)host((uintptr_t)stack)));
        windows_guest_free(&memory, stack, 4 * UNIT);
        window_kept((uintptr_t)stack);
    }

    fork_cases(setting, chunked);
    windows_release_allocations(&memory, allocations);
    return check_result();
}
