#ifndef ELF_RUNTIME_CORE_MM_GUEST_PAGED_APART_H
#define ELF_RUNTIME_CORE_MM_GUEST_PAGED_APART_H

// Pages apart (core/mm/guest_paged.h's exception; guest_paged.c's alone): pages of shared memory
// whose bytes are not at their chunk's slot + their offset, because the chunk's slot holds other
// memory. Linux has memory a page at a time; a paged window has a chunk where each of its chunks'
// pages is, and the two cannot be one chunk where a chunk holds both shared memory and memory that
// is not (only MAP_FIXED, or mremap to a place of the caller's, puts them in one: the layout gives
// shared memory whole 64 KiB granules, core/mm/mm.h). There, each page of shared memory is apart:
//
//   - its bits have GUEST_WINDOW_PAGE_APART (arch/window.h), and the host address of its bytes is
//     here, which readers get through GuestWindow.apart;
//   - it holds the chunk its bytes are in (GuestPagedHost.hold), once a page;
//   - its chunk's load and store entries are 0 (guest_paged.c's settle), so that translated code
//     and the interpreter take every access of the chunk to the window's pages: slower, for the
//     pages of such chunks only, and as Linux has them.
//
// The slot of a chunk then holds what its other pages are, as any chunk's does: the window's own
// memory, a chunk a fork shares until written, the chunk of zeroes. A chunk's slot never holds both
// shared memory and other memory.
//
// The pages apart are kept in order of their number, in memory of their own: none at all where a
// window has none, so that its tables are zero again once every mapping is gone.

#include "guest_paged.h"

#include <stddef.h>
#include <stdint.h>

// Room for `more` pages apart besides the window's: what comes before what cannot fail. 0 or -ENOMEM.
int guest_paged_apart_reserve(GuestPaged *window, size_t more);
// Page `page` (its number: address >> GUEST_WINDOW_PAGE_SHIFT) is apart from now on, its bytes at host
// address `at` (a page in a chunk of the host's, which the page holds): `bits` are its bits, with
// GUEST_WINDOW_PAGE_APART. What it was apart at before it lets go. Room for it is reserved.
void guest_paged_apart_set(GuestPaged *window, uint64_t page, uintptr_t at, unsigned bits);
// The pages of [first, end) (numbers) that are apart are not from now on: each lets go of its chunk,
// and its bits are 0.
void guest_paged_apart_drop(GuestPaged *window, uint64_t first, uint64_t end);
// Where the bytes of page `page` are: apart, or at its chunk's slot (0 where it has none).
uintptr_t guest_paged_apart_bytes(const GuestPaged *window, uint64_t page);
// GuestWindow.apart: the host address of page `page` of `view`, a GuestPaged's, which is apart.
uintptr_t guest_paged_apart_view(const GuestWindow *view, uint64_t page);

// [start, start + size) (whole pages of one chunk) is new shared memory from now on, allowing `bits`
// (with GUEST_PAGED_SHARED), in a chunk whose slot cannot have it: apart, in a new chunk of zeroes at
// the same place in it. 0 or -ENOMEM, with nothing changed. The caller settles the chunk.
int guest_paged_apart_new(GuestPaged *window, uint64_t start, uint64_t size, unsigned bits);
// The shared memory in chunk `chunk`'s slot, outside [low, high), is apart from now on, where it is:
// so that the slot may have other memory. 0 or -ENOMEM, with nothing changed. The caller settles.
int guest_paged_apart_out(GuestPaged *window, uint64_t chunk, uint64_t low, uint64_t high);
// [to, to + size) of `window` (whole pages of one chunk) is the shared memory [from, from + size) of
// `source` (whole pages of one chunk; `source` may be `window`) from now on, apart, allowing `bits`
// (with GUEST_PAGED_SHARED): what either writes there the other reads. 0, -EFAULT where `source` has
// no shared memory there, or -ENOMEM, with nothing changed. The caller settles.
int guest_paged_apart_take(GuestPaged *window, uint64_t to, const GuestPaged *source, uint64_t from,
                           uint64_t size, unsigned bits);

#endif
