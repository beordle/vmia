#ifndef ELF_RUNTIME_DARWIN_GUEST_ADVICE_H
#define ELF_RUNTIME_DARWIN_GUEST_ADVICE_H

// madvise(2) on guest memory that core/mm/mm.h keeps on a macOS host, for both of its MmHosts (the
// checkpoint reservation's, checkpoint_memory.c, and a guest window's, window_memory.c): Linux's
// rules are core's (mm_advise_discarding); this discards as they say, piece by piece where the
// window lays the range out on the host (guest_window_each_piece). macOS's own MADV_DONTNEED and
// MADV_FREE only advise, so private anonymous memory is mapped anew, zero, and a private file
// mapping's pages are mapped from their file again. For that the host keeps, beside its mappings,
// the host file behind each private file mapping it made (darwin_advice_mapped), which nothing else
// keeps: core's region list does not name a private mapping's file.
//
// Callers keep changes to the guest's memory one at a time (the process lock), as core/mm does.

#include "arch/window.h"
#include "core/mm/mm.h"

#include <stdint.h>

// [start, start + size) at guest addresses now holds a new host mapping: of host file `fd` from
// `offset` on when `private_file`, and then the file is kept for it; otherwise (anonymous or shared
// memory) whatever was kept for the range goes. 0, or a negative Linux errno (-LINUX_ENOMEM, or
// the host's when it cannot keep the file), with nothing kept for the range.
int darwin_advice_mapped(uint64_t start, uint64_t size, int fd, int private_file, uint64_t offset);
// Nothing is mapped in [start, start + size) any more.
void darwin_advice_unmapped(uint64_t start, uint64_t size);

// MmHost.advise for a space whose guest address g is at host address guest_window_host(view, g)
// (a zeroed view: the host's own address).
int darwin_advice_advise(const GuestWindow *view, const MmSpace *space, uint64_t start, uint64_t size,
                         uint64_t advice);

#endif
