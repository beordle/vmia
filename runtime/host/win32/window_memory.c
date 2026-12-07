// A guest window on a Windows host (window_memory.h): what core/mm/guest_window.h asks of the host,
// on placeholders. host/win32/memory.c keeps the guest's mappings in it.

#include "window_memory.h"
#include "memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

// ---- What core/mm/guest_window.h asks of the host ------------------------------------------------

static void *placeholder(void *at, uint64_t size) {
    return windows_placeholders()->reserve(NULL, at, (SIZE_T)size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                           PAGE_NOACCESS, NULL, 0);
}

// [at, at + size), part of a placeholder, a placeholder of its own.
static int split(uintptr_t at, uint64_t size) {
    MEMORY_BASIC_INFORMATION run;
    if (!VirtualQuery((void *)at, &run, sizeof(run)) || run.State != MEM_RESERVE) return -1;
    // A placeholder of its own already (VirtualQuery may show part of a larger one alike).
    if ((uintptr_t)run.AllocationBase == at && (uintptr_t)run.BaseAddress == at && run.RegionSize == size) return 0;
    return VirtualFree((void *)at, (SIZE_T)size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ? 0 : -1;
}

// A placeholder of `size` bytes aligned to `alignment`: one of size + alignment, whose head and tail
// are split off and given back.
static uintptr_t host_reserve(uint64_t size, uint64_t alignment) {
    unsigned char *reserved = placeholder(NULL, size + alignment);
    if (!reserved) return 0;
    uintptr_t start = ((uintptr_t)reserved + alignment - 1) & ~(uintptr_t)(alignment - 1);
    uintptr_t end = start + size, reserved_end = (uintptr_t)reserved + size + alignment;
    if (start > (uintptr_t)reserved && !split((uintptr_t)reserved, start - (uintptr_t)reserved))
        VirtualFree(reserved, 0, MEM_RELEASE);
    if (reserved_end > end && !split(end, reserved_end - end)) VirtualFree((void *)end, 0, MEM_RELEASE);
    return start;
}

static int host_reserve_at(uintptr_t at, uint64_t size) { return placeholder((void *)at, size) ? 0 : -1; }

static void *host_zeroed(uint64_t size) { return VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }

// A view of a fresh section, filled where nothing translated code reads can see it, then put in
// place of the table's placeholder at once (MEM_REPLACE_PLACEHOLDER). The section goes with its last
// view.
static void host_make_page(uintptr_t at, size_t size, int64_t fill) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    int64_t *fresh = section ? MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size) : NULL;
    if (!fresh) ExitProcess(70); // no memory for a page of the window's tables
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    UnmapViewOfFile(fresh);
    if (split(at, size) ||
        windows_placeholders()->map(section, GetCurrentProcess(), (void *)at, 0, size, MEM_REPLACE_PLACEHOLDER,
                                    PAGE_READWRITE, NULL, 0) != (void *)at)
        ExitProcess(70);
    CloseHandle(section);
}

static void host_yield(void) { SwitchToThread(); }

// Every allocation in [at, at + size) goes, whatever it is now: a view (of the guest's shared
// mappings, of the tables' pages), a reservation or a placeholder. They are listed first, while all
// of the range is still the window's, and released after: address space the first releases give
// back may be taken at once by another thread (another guest process's new window, a thread's
// stack), which a walk that queried as it released would release too.
static void host_release(uintptr_t at, uint64_t size) {
    uintptr_t end = at + size;
    size_t count = 0, capacity = 0;
    struct Held {
        void *base;
        int view;
    } *held = NULL;
    MEMORY_BASIC_INFORMATION run;
    for (uintptr_t next = at; next < end && VirtualQuery((void *)next, &run, sizeof(run));
         next = (uintptr_t)run.BaseAddress + run.RegionSize) {
        if (run.State == MEM_FREE || (count && held[count - 1].base == run.AllocationBase)) continue;
        if (count == capacity) {
            struct Held *larger = realloc(held, (capacity = capacity ? 2 * capacity : 64) * sizeof(*held));
            if (!larger) ExitProcess(70); // no memory to give the window back with
            held = larger;
        }
        held[count++] = (struct Held){run.AllocationBase, run.Type == MEM_MAPPED};
    }
    for (size_t index = 0; index < count; ++index)
        if (held[index].view) UnmapViewOfFile(held[index].base);
        else VirtualFree(held[index].base, 0, MEM_RELEASE);
    free(held);
}

// A Windows process has 128 TiB of address space, as Linux's x86-64: slots go 64 GiB of the guest's at
// a time. The tables' pages are the views' granularity (64 KiB), not the host's pages.
static const GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .release = host_release,
    .page_size = 0x10000, .group_bytes = UINT64_C(64) << 30,
};

// ---- The window ------------------------------------------------------------------------------------

enum { WINDOW_GIB = 64, WINDOW_SHIFT = 30 };

// A number of the setting after `text` (":N"), else `otherwise`; *text moves past it.
static int number_of(const char **text, uint64_t otherwise, uint64_t *out) {
    *out = otherwise;
    if (**text != ':') return **text ? -1 : 0;
    char *end;
    *out = strtoull(*text + 1, &end, 10);
    if (end == *text + 1) return -1;
    *text = end;
    return 0;
}

const char *windows_window_open(WindowsWindow *window, const char *setting) {
    if (!setting || !*setting || !strcmp(setting, "0")) return NULL;
    if (!windows_placeholders()) return "a guest window needs the placeholder calls (VirtualAlloc2), which this host lacks";
    if (strlen(setting) >= sizeof(window->setting)) return "the guest window's setting is too long";
    int error;
    const char *rest;
    uint64_t gib, shift;
    if (!strncmp(setting, "linear", 6)) {
        rest = setting + 6;
        if (number_of(&rest, WINDOW_GIB, &gib) || *rest || !gib || gib % 4 || gib > 65536)
            return "ELFRUN_WINDOW_SIZE is not a multiple of 4 GiB";
        error = guest_window_linear(&window->tables, &window_host, gib << 30);
    } else if (!strncmp(setting, "chunked", 7) || !strncmp(setting, "1", 1)) {
        rest = setting + (setting[0] == '1' ? 1 : 7);
        if (number_of(&rest, WINDOW_GIB, &gib) || number_of(&rest, WINDOW_SHIFT, &shift) || *rest || !gib ||
            gib > 65536)
            return "ELFRUN_WINDOW_ARENA or ELFRUN_WINDOW_SHIFT is not a number";
        error = guest_window_chunked_init(&window->tables, &window_host, (unsigned)shift, gib << 30);
    } else {
        return "ELFRUN_WINDOW is not linear, chunked or 1";
    }
    if (error) return "cannot reserve the guest window";
    memcpy(window->setting, setting, strlen(setting) + 1);
    return NULL;
}

// Whether the loader's memory gone, all of `window` is placeholders again, which a window kept for
// the next process must be (core/mm/guest_window.h, guest_window_close). A chunked window's chunks
// outside its arena are core's to give back, and it is not checked.
static int emptied(WindowsWindow *window) {
    const GuestWindow *view = windows_window_view(window);
    if (!view) return 0;
    windows_release_allocations(&(GuestMemory){.window = view}, window->loader);
    window->loader = NULL;
    if (guest_window_chunked(view)) return 0;
    MEMORY_BASIC_INFORMATION run;
    for (uintptr_t at = view->base, end = view->base + view->size; at < end;
         at = (uintptr_t)run.BaseAddress + run.RegionSize)
        if (!VirtualQuery((void *)at, &run, sizeof(run)) || run.State != MEM_RESERVE || run.Type != MEM_PRIVATE)
            return 0;
    return 1;
}

void windows_window_close(WindowsWindow *window) {
    if (emptied(window)) {
        guest_window_close(&window->tables);
    } else {
        windows_allocations_free(window->loader);
        guest_window_destroy(&window->tables);
    }
    *window = (WindowsWindow){0};
}

const GuestWindow *windows_window_view(const WindowsWindow *window) {
    return guest_window_active(&window->tables.view) ? &window->tables.view : NULL;
}

// The view is the tables' first member, and the tables the window's.
_Static_assert(offsetof(WindowsWindow, tables) == 0 && offsetof(GuestWindowTables, view) == 0,
               "a window's view is where the window is");
WindowsWindow *windows_window_of(const GuestWindow *view) { return (WindowsWindow *)(uintptr_t)view; }

int windows_window_table_fault(WindowsWindow *window, uintptr_t address) {
    return windows_window_view(window) ? guest_window_table_fault(&window->tables, address) : 0;
}
