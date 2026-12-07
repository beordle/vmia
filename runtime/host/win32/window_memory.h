#ifndef ELF_RUNTIME_WINDOWS_WINDOW_MEMORY_H
#define ELF_RUNTIME_WINDOWS_WINDOW_MEMORY_H

// A guest address space in a guest window on a Windows host (arch/window.h; core/mm/guest_window.h;
// refactor/22-single-process.md, sections 13 to 15), as host/linux/window_memory.c and
// host/darwin/window_memory.c are on theirs. Both Windows workers keep their memory here when the
// launcher hands them a window (WindowsWorkerOptions.window, from ELFRUN_WINDOW), an experiment
// that is off by default.
//
// The window is placeholders (VirtualAlloc2 MEM_RESERVE_PLACEHOLDER: address space no one else gets,
// with no memory and no commit charge), reserved whole at once: a linear window's size, a chunked
// window's arena and the slot groups core/mm/guest_window.c gives the chunks the guest maps beyond it.
// host/win32/memory.c keeps the guest's memory in it as it keeps it at the guest's own addresses
// without a window: a private mapping's granules become a reservation of the guest's
// (MEM_REPLACE_PLACEHOLDER) and a shared one's a view (MapViewOfFile3), piece by piece where the
// window lays the guest's addresses out on the host (guest_window_each_piece); what the guest gives
// back becomes a placeholder again (MEM_PRESERVE_PLACEHOLDER), coalesced with the placeholders next
// to it. A chunked window's tables are made 64 KiB at a time (the views' granularity), each a view of
// a section filled before it replaces its placeholder, so that translated code on another thread
// finds a page either not there or whole.
//
// Without the placeholder calls (Windows before 10 1803, --debug no-placeholders) there is no window.

#include "core/mm/guest_window.h"

#include <stddef.h>
#include <stdint.h>

// The window `setting` asks for: "linear[:GIB]" (GIB a multiple of 4, default 64; 4 is the 4 GiB
// mode, which holds every access on AArch64), or "chunked[:ARENA_GIB[:SHIFT]]" ("1" too: the guest's
// whole address space in chunks of 2^SHIFT bytes, default 30, with an arena of ARENA_GIB, default 64),
// reserved once, before anything else of the guest's. NULL or "" or "0": none. NULL, or why there is
// no window.
const char *windows_window_start(const char *setting);

// The window, or NULL when the process has none; its tables, which the memory's mappings give slots
// in (core/mm/guest_window.h).
const GuestWindow *windows_window(void);
GuestWindowTables *windows_window_tables(void);

// The setting the window was started with ("" for none), which a fork child starts its own with.
const char *windows_window_setting(void);

// A fault at host address `address`: when it is in a page of a chunked window's tables not made yet,
// the page is made, and the access that faulted can go again (1); else 0.
int windows_window_table_fault(uintptr_t address);

#endif
