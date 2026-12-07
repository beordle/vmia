#ifndef ELF_RUNTIME_WINDOWS_WINDOW_MEMORY_H
#define ELF_RUNTIME_WINDOWS_WINDOW_MEMORY_H

// A guest address space in a guest window on a Windows host (arch/window.h; core/mm/guest_window.h;
// refactor/22-single-process.md, sections 13 to 16), as host/linux/window_memory.c and
// host/darwin/window_memory.c are on theirs. Both Windows workers keep their memory here when the
// launcher hands them a window (WindowsWorkerOptions.window, from ELFRUN_WINDOW), an experiment
// that is off by default.
//
// A window is an object of its own (WindowsWindow), one for each guest address space: a host process
// that runs several guest processes (core/task/inprocess.h) has one for each of them. A
// GuestMemory's `window` points at its view (windows_window_view), and host/win32/memory.c finds the
// rest of it from there (windows_window_of).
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

struct WindowsAllocation;

typedef struct WindowsWindow {
    GuestWindowTables tables; // first: its view is what GuestMemory.window points at
    // The reservations of windows_guest_alloc in it (the loader's: its stack and vDSO, and what a
    // fork child reserves again), which are the guest's as an image's are, though no image lists them
    // (host/win32/memory.c; without a window, the arena holds guest memory only).
    struct WindowsAllocation *loader;
    char setting[64]; // what it was opened with ("" for none), which a fork child opens its own with
} WindowsWindow;

// Opens `window` as `setting` asks: "linear[:GIB]" (GIB a multiple of 4, default 64; 4 is the 4 GiB
// mode, which holds every access on AArch64), or "chunked[:ARENA_GIB[:SHIFT]]" ("1" too: the guest's
// whole address space in chunks of 2^SHIFT bytes, default 30, with an arena of ARENA_GIB, default 64),
// reserved once, before anything else of the guest's. NULL or "" or "0": none, and `window` stays
// closed. NULL, or why there is no window. `window` is zero beforehand.
const char *windows_window_open(WindowsWindow *window, const char *setting);

// Gives back everything `window` holds: its reservation and whatever the guest still maps there, its
// tables, the loader's list. For a guest process that ends while its host process goes on
// (refactor/22-single-process.md, section 15). The caller has let go of the guest's own lists of
// it (windows_image_release). `window` is closed afterwards.
void windows_window_close(WindowsWindow *window);

// Makes `window`, whose guest memory the caller gave back (windows_image_release), empty again for
// another guest address space to take: the loader's memory goes, and every part of it must be a
// placeholder again. Reserving a window costs as much as it is big under wine (its table of page
// protections), and a guest process that ends while the host process goes on leaves one that the
// next can take. 0, or -1 when it cannot be reused (a chunked window, whose slots stay where they
// were given; something left in it): the caller closes it.
int windows_window_empty(WindowsWindow *window);

// The view of `window` (GuestMemory.window), NULL when it is closed.
const GuestWindow *windows_window_view(const WindowsWindow *window);

// The window whose view is `view` (a GuestMemory.window these functions gave), NULL for NULL.
WindowsWindow *windows_window_of(const GuestWindow *view);

// A fault at host address `address`: when it is in a page of a chunked window's tables not made yet,
// the page is made, and the access that faulted can go again (1); else 0.
int windows_window_table_fault(WindowsWindow *window, uintptr_t address);

#endif
