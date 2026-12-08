#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_H

// Guest memory in a WebAssembly memory (refactor/34-wasm.md, section 4.1): one guest process's
// address space is a linear guest window (arch/window.h) of WASM_SPACE_BYTES in the module's own
// linear memory, guest address g at host address base + g. The memory system calls are
// core/mm/mm.h's on the window; this gives them its MmHost: a mapping writes zeroes or the file's
// bytes into the window, and unmapping and protecting change nothing in it.
//
// What the model leaves out:
//   - No page protection. Guest code (the interpreter's direct path, IrMemory.delta = base) reaches
//     every byte of the window: an access to an unmapped page or a write to a read-only one does not
//     fault (34-wasm.md section 4.4 is the software page protection that will). Core's own copies
//     check the region list as on every host.
//   - The window's base is the allocator's, page aligned, not GUEST_WINDOW_ALIGN: the interpreter
//     adds the base to each address; translated code (a later tier) would need the alignment.
//
// Growing. A process's window starts at WASM_SPACE_BYTES, which most programs never fill, so that
// tens of processes fit in one module's memory; what a process places that finds no room in it
// makes it larger (MmHost.grow): twice as large, or as large as the mapping needs, up to
// WASM_SPACE_MOST. The mappings keep their guest addresses; their bytes are copied to a new block
// and the old one given back, so the window's base moves. Nothing of the host's holds a pointer
// into the window across a system call: the worker reads the base and `high` again after each
// (IrMemory, its translations' context), and shared mappings (below) name guest addresses. A fork's
// child grows to its parent's size before the copy (mm_fork_copy). Each placement's arena is the
// window's top, so a window that grew places above what was there.
//
// Shared mappings. A window is one piece of the module's memory, so a page of it cannot be the page
// of a memory object (host_memory.c) that another window or the kernel sees too. A shared mapping
// (MAP_SHARED of a tmpfs file or memfd, and shared anonymous memory once a fork shares it) is
// therefore a copy in the window, a WasmShare, which the host keeps coherent with the object. The
// rule that makes the copies exact rather than approximate is M:1 (34-wasm.md section 6): only one
// guest thread runs at a time, so another space's writes can only be seen after a switch of space,
// and the kernel's reads and writes of an object happen between guest instructions. So:
//   - an object has an owner, the space whose mappings may hold bytes newer than the object's;
//   - before a space's guest code runs (wasm_space_enter, at every slice), each object it maps that
//     another space owns has that space's writable mappings copied into it, and then its bytes into
//     this space's mappings, and this space becomes the owner;
//   - the kernel's reads of an object first copy the owner's mappings of the range into it, and its
//     writes are copied into every mapping of the range (host_memory_fetch, host_memory_publish);
//   - unmapping copies the owner's mapping back first, and a fork's shared mapping (MmHost.share) is
//     the object's bytes, the parent's first copied in. Shared anonymous memory gets its object at
//     its first fork.
// What is not coherent: two mappings of one object in the same window at once (Linux shows a write
// through one in the other at once; here only after it reached the object, at the next switch of
// space or kernel access). That needs a window whose pages can be another's, the strict tier of
// 34-wasm.md section 4.2. The cost is a copy of what two spaces share each time they take turns;
// nothing for memory only one space maps.
//
// The window is the process's KernelLocks.mm's, as every host's: the dispatcher serializes the calls
// that change it.

#include "core/guest.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>

enum { WASM_SPACE_LOW = 0x10000 }; // the usual vm.mmap_min_addr
#define WASM_SPACE_BYTES (UINT64_C(128) << 20) // where a window starts ("Growing")
#define WASM_SPACE_MOST (UINT64_C(3) << 30)    // and the most it grows to: a wasm32 memory is 4 GiB
enum { WASM_SPACE_ALIGN = 65536 };               // a window's base and size are multiples of this

// Who is told of the space's code (worker/wasm_x86_64.c, for translations made ahead of time,
// refactor/39-aot.md section 6): `mapped`, of a private mapping of a file's bytes (`length` of them
// at `contents`) from `offset` at [start, start + size) that is not writable (code, or read-only
// data: the host is not told which); `changed`, before anything else happens to [start, start +
// size) (unmapped, mapped over, moved, made writable), so that what it knew of code there is
// forgotten.
typedef struct {
    void (*mapped)(void *context, uint64_t start, uint64_t size, const void *contents, uint64_t length,
                   uint64_t offset);
    void (*changed)(void *context, uint64_t start, uint64_t size);
} WasmCodeWatch;

typedef struct WasmShare WasmShare;

typedef struct WasmSpace {
    GuestMemory memory;
    GuestWindow window;
    unsigned char *base;
    uint64_t low, high;
    uint64_t brk_start, brk;
    const WasmCodeWatch *watch; // NULL: nobody
    void *watch_context;
    WasmShare *shares; // its shared mappings of memory objects ("Shared mappings")
} WasmSpace;

// An empty space of WASM_SPACE_BYTES (it grows: "Growing") with the guest's pages of `page_size` bytes. 0 or -ENOMEM.
int wasm_space_init(WasmSpace *space, size_t page_size);
// Before the space's guest code runs: its shared mappings hold the newest bytes of what they map
// ("Shared mappings").
void wasm_space_enter(WasmSpace *space);
// Unmaps everything (execve), keeping the window.
void wasm_space_reset(WasmSpace *space);
// Gives the window back, with the region list.
void wasm_space_destroy(WasmSpace *space);
// The space as core/mm/mm.h changes it.
MmSpace wasm_space_view(WasmSpace *space);
// The main thread's stack of `size` bytes where the layout puts it, kept apart from the region list
// (GuestMemory.stack). The address, or a negative Linux errno.
int64_t wasm_space_map_stack(WasmSpace *space, uint64_t size);
// What a loader fills itself: `size` bytes, readable and writable, where the layout puts what the
// loader places (mm_place). The address, or a negative Linux errno.
int64_t wasm_space_reserve(WasmSpace *space, uint64_t size);

#endif
