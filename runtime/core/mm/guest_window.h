#ifndef ELF_RUNTIME_CORE_MM_GUEST_WINDOW_H
#define ELF_RUNTIME_CORE_MM_GUEST_WINDOW_H

// The host's side of a guest window (arch/window.h), the same for every host: the window's
// reservation, and for a chunked window its tables, made a page at a time as they are first used,
// and the host slot of each chunk the guest uses. A host gives what it alone can do
// (GuestWindowHost); its MmHost (core/mm/mm.h) maps, protects and unmaps guest memory piece by
// piece where this puts it (guest_window_each_piece).
//
// Where a chunk's slot goes: the arena's chunks, where what the kernel places goes, are one
// reservation from the start, at deltas that are all the same; any other chunk gets one as the guest
// first maps in it, with every chunk of its group (GuestWindowHost.group_bytes) that has none, and
// the delta of the chunk before them where the host has room there (so that guest mappings next to
// each other lie on the host in one piece, as core's copies and the host's own calls like to find
// them). A run of slots takes the chunk after it too, at its delta, so that the end of a mapping (a
// stack's top) converts as its last byte does. Slots stay once given.
//
// A page of the tables is made whole elsewhere, every entry GUEST_WINDOW_NO_CHUNK, and put in its
// place at once (GuestWindowHost.make_page), so that translated code on another thread finds the page
// either not there, and faults (guest_window_table_fault), or whole.

#include "arch/window.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    // A new reservation of `size` bytes aligned to `alignment`: no access, no memory, no commit
    // charge. Its address, or 0.
    uintptr_t (*reserve)(uint64_t size, uint64_t alignment);
    // The same at `at`, only where nothing is: 0, or -1.
    int (*reserve_at)(uintptr_t at, uint64_t size);
    // `size` bytes of readable and writable memory, zero, for the tables' bookkeeping, or NULL.
    void *(*zeroed)(uint64_t size);
    // The page of `size` bytes at `at` (a reservation's) made at once, readable and writable, every
    // 8 bytes `fill`. Never fails (a host that cannot ends the process). Async-signal-safe.
    void (*make_page)(uintptr_t at, size_t size, int64_t fill);
    // Lets another thread run a while. Async-signal-safe.
    void (*yield)(void);
    // Gives back [at, at + size) of a reservation (reserve, reserve_at, zeroed), whatever is mapped
    // there now (guest_window_destroy).
    void (*release)(uintptr_t at, uint64_t size);
    size_t page_size; // the host's
    // How much of the guest's address space a slot reservation takes at once: the aligned group of
    // chunks a chunk is in, those of it without a slot (a power of two; at least a chunk). A host with
    // address space to spare takes much, and the guest's mappings next to each other lie next to each
    // other on the host; one without takes a chunk at a time.
    uint64_t group_bytes;
} GuestWindowHost;

typedef struct {
    GuestWindow view; // what readers read: GuestMemory.window and the engines point here
    const GuestWindowHost *host;
    // A chunked window's: the tables, which this writes; whether each page is made (0 not made, 1
    // being made, 2 made; the first table_bytes of the tables can be made); the arena's end.
    int64_t *delta, *reverse;
    uint8_t *ready;
    uint64_t table_bytes;
    uint64_t arena_end;
} GuestWindowTables;

// A linear window of `size` bytes, reserved, aligned to GUEST_WINDOW_ALIGN. 0, or a negative Linux
// errno.
int guest_window_linear(GuestWindowTables *window, const GuestWindowHost *host, uint64_t size);

// A chunked window of chunks of 2^shift bytes, with the arena [0, arena) (rounded up to a chunk) in
// one piece. Host slots fit in GUEST_WINDOW_HOST_BITS. 0, or a negative Linux errno.
int guest_window_chunked_init(GuestWindowTables *window, const GuestWindowHost *host, unsigned shift,
                              uint64_t arena);

// Gives back everything the window holds on the host: its reservation (a linear window), or each
// chunk's slot, the tables and their bookkeeping (a chunked one); what the guest mapped there goes
// with it. For a guest process that ends while its host process goes on
// (refactor/22-single-process.md, section 15). The window is empty afterwards.
void guest_window_destroy(GuestWindowTables *window);

// ---- Closed windows kept for the next guest process ---------------------------------------------
//
// A host process that runs several guest processes (refactor/22-single-process.md, section 15) makes
// a window for each fork child and each vfork child's execve, and gives it back as the process ends:
// reserving, making the tables' first pages and giving them back cost more than the rest of the
// fork's bookkeeping (each a change to the host's address space, under its lock, beside the other
// processes' threads). guest_window_close keeps a closed window instead, up to GUEST_WINDOW_KEPT of
// them in the host process, and guest_window_linear and guest_window_chunked_init hand one out again
// for a window of the same kind from the same host, as the engines' spaces are kept and handed out
// (LinuxEngine.close).
//
// What a kept window holds of its last process: nothing the next can see. The caller unmapped every
// mapping the guest had, so that all of it is the host's reservation again, which holds nothing and
// faults (MmHost.unmap); and guest_window_close gives back the slots of a chunked window's chunks
// outside the arena, their entries GUEST_WINDOW_NO_CHUNK again, found from the pages of the reverse
// table that are made, never touching the others. The arena's slots stay, at the deltas a new window
// gives them. Translations are the engines': an engine space is closed, its translations dropped,
// before its window is, and code translated for one window runs in any of its kind
// (refactor/27-shared-translations.md, section 12).
enum { GUEST_WINDOW_KEPT = 8 };

// The window, whose guest mappings are all gone (the caller unmapped them), is the caller's no more:
// kept for the next (above), or, when GUEST_WINDOW_KEPT are kept already, given back
// (guest_window_destroy). The window is empty afterwards.
void guest_window_close(GuestWindowTables *window);
// How many windows the host process keeps (guest_window_close), for tests.
unsigned guest_window_kept(void);
// Gives back every window kept (guest_window_destroy), for tests and leak checks.
void guest_window_drop_kept(void);

// A fault at host address `address`: when it is in a page of the tables not made yet, this makes it,
// and the access that faulted can go again (1); else 0. Async-signal-safe.
int guest_window_table_fault(GuestWindowTables *window, uintptr_t address);

// Slots for every chunk of [start, start + size) that has none (a chunked window; nothing to do for a
// linear one). 0, or a negative Linux errno. The caller keeps the window's changes one at a time.
int guest_window_give_slots(GuestWindowTables *window, uint64_t start, uint64_t size);

// Calls `each` on each piece of [start, start + size) that lies on the host in one piece
// (guest_window_piece), with its host address, but those of chunks with no slot, where the host has
// nothing; stops at the first that fails, with its result.
typedef int (*GuestWindowPiece)(void *host, uint64_t guest, uint64_t size, void *context);
int guest_window_each_piece(const GuestWindow *window, uint64_t start, uint64_t size, GuestWindowPiece each,
                            void *context);

#endif
