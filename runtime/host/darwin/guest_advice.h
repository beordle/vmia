#ifndef ELF_RUNTIME_DARWIN_GUEST_ADVICE_H
#define ELF_RUNTIME_DARWIN_GUEST_ADVICE_H

// madvise(2) on guest memory that core/mm/mm.h keeps on a macOS host (window_memory.h: the checkpoint
// reservation, a linear or a chunked guest window): Linux's rules are core's
// (mm_advise_discarding); this discards as they say, piece by piece where the window lays the range
// out on the host (guest_window_each_piece). macOS's own MADV_DONTNEED and
// MADV_FREE only advise, so private anonymous memory is mapped anew, zero, and a private file
// mapping's pages are mapped from their file again. For that the host keeps, beside its mappings,
// the host file behind each private file mapping it made (darwin_advice_mapped), which nothing else
// keeps: core's region list does not name a private mapping's file.
//
// Each address space keeps its own (DarwinAdvice, window_memory.h's DarwinGuestSpace.advice); the
// descriptors of the files are the host process's, one for every mapping of a file in any of its
// spaces. Callers keep changes to the guest's memory one at a time (the host process's lock), as
// core/mm does.

#include "arch/window.h"
#include "core/mm/mm.h"

#include <stdint.h>

// The private file mappings of one address space, at its guest addresses.
typedef struct {
    struct DarwinAdviceKept *kept;
    size_t count, capacity;
} DarwinAdvice;

// [start, start + size) at guest addresses of `advice`'s space now holds a new host mapping: of host file `fd` from
// `offset` on when `private_file`, and then the file is kept for it; otherwise (anonymous or shared
// memory) whatever was kept for the range goes. 0, or a negative Linux errno (-LINUX_ENOMEM, or
// the host's when it cannot keep the file), with nothing kept for the range.
int darwin_advice_mapped(DarwinAdvice *advice, uint64_t start, uint64_t size, int fd, int private_file, uint64_t offset);
// Nothing is mapped in [start, start + size) any more.
void darwin_advice_unmapped(DarwinAdvice *advice, uint64_t start, uint64_t size);
// A fork (refactor/22-single-process.md, section 15): `child`, whose space has a copy of the parent's
// mappings (mm_fork_copy), keeps the files the parent keeps, at the same guest addresses, so that its
// pages of a private file mapping read what the file holds again once discarded, as Linux's do.
// 0, or -LINUX_ENOMEM with nothing kept.
int darwin_advice_forked(DarwinAdvice *child, const DarwinAdvice *parent);
// Everything `advice` keeps goes (its space goes).
void darwin_advice_release(DarwinAdvice *advice);

// MmHost.advise for a space whose guest address g is at host address guest_window_host(view, g)
// (a zeroed view: the host's own address).
int darwin_advice_advise(DarwinAdvice *files, const GuestWindow *view, const MmSpace *space, uint64_t start,
                         uint64_t size, uint64_t advice);

#endif
