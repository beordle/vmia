#ifndef ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H
#define ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H

// Where the guest's memory is on a macOS host when core/mm/mm.h keeps it: the one owner of that
// (refactor/22-single-process.md, sections 13 and 14, "接进 engine 和 worker"). Three configurations
// of one provider, chosen once by the worker (worker/darwin_aarch64.c) before the guest's memory:
//
// - the checkpoint reservation (darwin_window_init_reserved): 8 GiB at 0x8000000000, where guest
//   addresses are the host's (an identity window, which translated code needs no conversion for).
//   What a checkpointed guest without ELFRUN_WINDOW runs in;
// - a linear guest window (darwin_window_init_linear) and a chunked one (darwin_window_init_chunked,
//   arch/window.h; core/mm/guest_window.h), as host/linux/window_memory.c's on Linux: the window's
//   reservation (mach_vm_map, no access and no memory), the guest's mappings put in it with
//   MAP_FIXED where the window puts the guest's addresses, and what the guest unmaps reserved again.
//
// In each, core's memory calls run on darwin_guest_memory_space, piece by piece where the window lays
// the guest's memory out on the host (guest_window_each_piece; an identity window is one piece), and a
// snapshot is taken and restored through that MmSpace: it records guest addresses, so it restores in
// any configuration whose guest address space holds its mappings (the checkpoint reservation's
// [0x8000000000, +8 GiB), a linear window's [64 KiB, size), a chunked window's whole 47 bits), and
// core refuses one that does not fit, saying where. Without any (no checkpoint, no ELFRUN_WINDOW) the
// guest's memory is the host's own, at host addresses, outside core/mm (darwin_guest.c's own calls).
// Compiled only: nothing here has run on a Mac yet.

#include "core/mm/guest_window.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// The checkpoint reservation. 0, or a negative Linux errno (-LINUX_ENOMEM where the host has memory
// of its own there).
int darwin_window_init_reserved(void);
// A linear window of `size` bytes (a multiple of 4 GiB; one of exactly 4 GiB is translated so that
// it holds every access: AARCH64_WINDOW_LINEAR_4G), or a chunked one of chunks of 2^shift bytes with
// an arena of `arena` bytes, where what the kernel places goes. 0, or a negative Linux errno.
int darwin_window_init_linear(uint64_t size);
int darwin_window_init_chunked(unsigned shift, uint64_t arena);

// Whether core/mm/mm.h keeps the guest's memory: one of the three is set up.
int darwin_guest_memory_managed(void);
// Whether guest addresses are the host's there (the checkpoint reservation), where a fixed-address
// program cannot go: its addresses are low, where macOS keeps its own memory (__PAGEZERO, the
// worker's image). A window holds one at its own guest addresses.
int darwin_guest_memory_identity(void);
// The window translated code converts through, or NULL (none, or the checkpoint reservation's
// identity, whose code is the ordinary kind).
const GuestWindow *darwin_window(void);

// A fault at host address `address`: when it is in a page of a chunked window's tables not made yet,
// the page is made, and the access that faulted can go again (1); else 0. Async-signal-safe.
int darwin_window_table_fault(uintptr_t address);

// core/mm/mm.h on the guest's memory, for `memory` (managed only).
MmSpace darwin_guest_memory_space(GuestMemory *memory);
// KernelSnapshotSave.read_file_page: the page at host address `address` (guest_memory_data's), a
// page that lies on the host in one piece. A page with no backing (past the end of a mapped file)
// reads as zero.
int darwin_guest_read_page(void *context, const void *address, void *page, size_t size);

// The loader's mappings, at guest addresses: mmap(2) of `size` bytes at guest address `hint` with
// MAP_FIXED, else where the memory has room, from the top of its placements down (the reservation's
// end, a linear window's, a chunked one's arena). The guest address, or MAP_FAILED with errno. Where
// the memory is not managed, mmap(2) itself, at host addresses.
void *darwin_guest_map(void *hint, size_t size, int protection, int flags, int fd, off_t offset);
// [address, address + size) unmapped (reserved again). 0, or -1 with errno.
int darwin_guest_unmap(void *address, size_t size);
// The host address of guest address `guest`.
void *darwin_guest_memory_at(uint64_t guest);
// The loader's placements start over at the top, once `memory` holds nothing (execve).
void darwin_guest_memory_reset(const GuestMemory *memory);

#endif
