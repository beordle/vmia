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

// A Windows process has 128 TiB of address space, as Linux's x86-64: slots go 64 GiB of the guest's at
// a time. The tables' pages are the views' granularity (64 KiB), not the host's pages.
static GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .page_size = 0x10000, .group_bytes = UINT64_C(64) << 30,
};

// ---- The window ------------------------------------------------------------------------------------

enum { WINDOW_GIB = 64, WINDOW_SHIFT = 30 };

static GuestWindowTables tables;
static char setting_text[64];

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

const char *windows_window_start(const char *setting) {
    if (!setting || !*setting || !strcmp(setting, "0")) return NULL;
    if (!windows_placeholders()) return "a guest window needs the placeholder calls (VirtualAlloc2), which this host lacks";
    if (strlen(setting) >= sizeof(setting_text)) return "the guest window's setting is too long";
    int error;
    const char *rest;
    uint64_t gib, shift;
    if (!strncmp(setting, "linear", 6)) {
        rest = setting + 6;
        if (number_of(&rest, WINDOW_GIB, &gib) || *rest || !gib || gib % 4 || gib > 65536)
            return "ELFRUN_WINDOW_SIZE is not a multiple of 4 GiB";
        error = guest_window_linear(&tables, &window_host, gib << 30);
    } else if (!strncmp(setting, "chunked", 7) || !strncmp(setting, "1", 1)) {
        rest = setting + (setting[0] == '1' ? 1 : 7);
        if (number_of(&rest, WINDOW_GIB, &gib) || number_of(&rest, WINDOW_SHIFT, &shift) || *rest || !gib ||
            gib > 65536)
            return "ELFRUN_WINDOW_ARENA or ELFRUN_WINDOW_SHIFT is not a number";
        error = guest_window_chunked_init(&tables, &window_host, (unsigned)shift, gib << 30);
    } else {
        return "ELFRUN_WINDOW is not linear, chunked or 1";
    }
    if (error) return "cannot reserve the guest window";
    memcpy(setting_text, setting, strlen(setting) + 1);
    return NULL;
}

const GuestWindow *windows_window(void) { return guest_window_active(&tables.view) ? &tables.view : NULL; }

GuestWindowTables *windows_window_tables(void) { return &tables; }

const char *windows_window_setting(void) { return setting_text; }

int windows_window_table_fault(uintptr_t address) {
    return windows_window() ? guest_window_table_fault(&tables, address) : 0;
}
