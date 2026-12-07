#ifndef ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H
#define ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H

// A guest address space in a guest window on a macOS host (arch/window.h; core/mm/guest_window.h;
// refactor/22-single-process.md, sections 13 and 14), as host/linux/window_memory.c is on Linux:
// the window's reservation (mach_vm_map, no access and no memory), the guest's mappings put in it
// with MAP_FIXED where the window puts the guest's addresses, and what the guest unmaps reserved
// again. The AArch64 worker (worker/darwin_aarch64.c, behind ELFRUN_WINDOW) keeps its memory here
// instead of at the host's own addresses; core's memory calls run on darwin_window_space, and the
// worker's loader maps through darwin_guest_map (checkpoint_memory.h), which is this window's then.
// Compiled only: nothing here has run on a Mac yet.

#include "core/mm/guest_window.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// A linear window of `size` bytes (a multiple of 4 GiB; one of exactly 4 GiB is translated so that
// it holds every access: AARCH64_WINDOW_LINEAR_4G), or a chunked one of chunks of 2^shift bytes with
// an arena of `arena` bytes, where what the kernel places goes. Once, before the guest's memory. 0,
// or a negative Linux errno.
int darwin_window_init_linear(uint64_t size);
int darwin_window_init_chunked(unsigned shift, uint64_t arena);

// The window, or NULL when the process has none.
const GuestWindow *darwin_window(void);

// A fault at host address `address`: when it is in a page of a chunked window's tables not made yet,
// the page is made, and the access that faulted can go again (1); else 0. Async-signal-safe.
int darwin_window_table_fault(uintptr_t address);

// core/mm/mm.h on the window, for `memory` (whose window is darwin_window()).
MmSpace darwin_window_space(GuestMemory *memory);

// For the loader (checkpoint_memory.h, darwin_guest_map): mmap(2) of `size` bytes at guest address
// `hint` with MAP_FIXED, else where the window has room, from the top of its placements down (a
// linear window's end, a chunked one's arena). The guest address, or MAP_FAILED with errno.
void *darwin_window_map(uint64_t hint, size_t size, int protection, int flags, int fd, off_t offset);
// [guest, guest + size) reserved again. 0, or -1 with errno.
int darwin_window_unmap(uint64_t guest, size_t size);
// The loader's placements start over at the top, once `memory` holds nothing (execve).
void darwin_window_reset(const GuestMemory *memory);

#endif
