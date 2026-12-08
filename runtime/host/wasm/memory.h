#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_H

// Guest memory in a WebAssembly memory (refactor/34-wasm.md, section 4.1): one guest process's
// address space is a linear guest window (arch/window.h) of WASM_SPACE_BYTES in the module's own
// linear memory, guest address g at host address base + g. The memory system calls are
// core/mm/mm.h's on the window; this gives them its MmHost: a mapping writes zeroes or the file's
// bytes into the window, and unmapping and protecting change nothing in it.
//
// The simplest model, and what it leaves out:
//   - No page protection. Guest code (the interpreter's direct path, IrMemory.delta = base) reaches
//     every byte of the window: an access to an unmapped page or a write to a read-only one does not
//     fault (34-wasm.md section 4.4 is the software page protection that will). Core's own copies
//     check the region list as on every host.
//   - No shared mappings (MmHost.share): a MAP_SHARED mapping of anonymous memory is the process's
//     own and a fork copies it; a shared file mapping is refused (-ENODEV).
//   - The window's base is the allocator's, page aligned, not GUEST_WINDOW_ALIGN: the interpreter
//     adds the base to each address; translated code (a later tier) would need the alignment.
//   - One size for every process; a guest that needs more address space fails with ENOMEM.
//
// The window is the process's KernelLocks.mm's, as every host's: the dispatcher serializes the calls
// that change it.

#include "core/guest.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>

enum { WASM_SPACE_LOW = 0x10000 }; // the usual vm.mmap_min_addr
#define WASM_SPACE_BYTES (UINT64_C(128) << 20)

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

typedef struct {
    GuestMemory memory;
    GuestWindow window;
    unsigned char *base;
    uint64_t low, high;
    uint64_t brk_start, brk;
    uint64_t *zero;             // a bit a 4 KiB page of the window: it is zero (memory.c, "The windows' pages")
    const WasmCodeWatch *watch; // NULL: nobody
    void *watch_context;
} WasmSpace;

// `bytes` of fresh memory, zeroed and never touched: new pages of the module's memory (memory.grow),
// which a wasm memory gives zeroed, as the instance's shared memory must be (core/instance/instance.h,
// "Zeroed is empty"): a page then costs the browser nothing until something is put in it, where
// calloc's memset would touch every page. Never given back, as the module's memory never is. NULL
// when the memory cannot grow so far.
void *wasm_memory_fresh(size_t bytes);
// An empty space of WASM_SPACE_BYTES with the guest's pages of `page_size` bytes: a window an ended
// process gave back (wasm_space_destroy), or fresh pages. 0 or -ENOMEM.
int wasm_space_init(WasmSpace *space, size_t page_size);
// Unmaps everything (execve), keeping the window.
void wasm_space_reset(WasmSpace *space);
// Gives the window back, with the region list: to the pool the next process's comes from; a wasm
// memory never shrinks, so the window's pages are used again (memory.c, "The windows' pages").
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
