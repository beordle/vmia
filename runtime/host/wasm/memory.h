#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_H

// Guest memory in a WebAssembly memory (refactor/34-wasm.md, section 4): each guest process's
// address space is a paged guest window (arch/window.h; core/mm/guest_paged.h) of WASM_SPACE_BYTES,
// in chunks of WASM_CHUNK_BYTES of the module's one linear memory, which a pool of the module's
// gives and takes back (memory.c, "The chunks"): a process holds the chunks it wrote, wherever they
// are, not a window of its own. The memory system calls are core/mm/mm.h's on the window; this
// gives them its MmHost: a mapping of zeroes is the one chunk of zeroes every process shares until
// something writes it (then the process gets a chunk of its own), a mapping of an image's file reads
// its bytes in place a chunk at a time until written (MmHost.reads_in_place; the program loader's
// too) and copies the rest, shared anonymous memory is chunks every process that holds it writes,
// unmapping gives back the chunks no mapping holds any more, protecting changes what each page
// allows, which the interpreter and translated code keep to (IrMemory.paged; IrWasmContext), a fork
// shares the parent's chunks with the child until one of them writes (MmHost.copy) and its shared
// memory for good (MmHost.share), and mremap moves a mapping's chunks where it can (MmHost.move).
//
// What it leaves out:
//   - A shared mapping of a file that has no memory object (an image's file, a host directory's) is
//     refused (-ENODEV); one of a tmpfs file or a memfd maps its object (below).
//   - MADV_DONTNEED of a private file mapping reads as zeroes afterwards, not the file's bytes.
//   - When there is no memory left for a chunk a write needs, the process cannot go on: a system
//     call that writes fails with -EFAULT, a guest instruction gets SIGBUS.
//
// Shared mappings of memory objects (MAP_SHARED of a tmpfs file or a memfd; Wayland's wl_shm needs
// them). An object's bytes are a block of the module's memory at a chunk's place (host_memory.c),
// and a mapping of it is those bytes (guest_paged_map_bytes): a chunk of the mapping that is a chunk
// of the object is the window's slot, every other page is apart (core/mm/guest_paged_apart.h). So
// every window that maps it, and the kernel through host_memory_map's view, read and write the same
// bytes, as on Linux; host_memory_fetch and host_memory_publish have nothing to do. Each chunk of an
// object a window holds holds the object (memory.c's hold and give), which goes once nothing holds
// it. A mapping that mremap moves or grows maps the object's bytes at its new place; past the
// object's capacity it reads as zeroes (Linux: SIGBUS).
//
// The window is the process's KernelLocks.mm's, as every host's: the dispatcher serializes the calls
// that change it.

#include "core/guest.h"
#include "core/mm/mm.h"
#include "core/mm/guest_paged.h"

#include <stddef.h>
#include <stdint.h>

enum {
    WASM_SPACE_LOW = 0x10000, // the usual vm.mmap_min_addr: chunk 0 is never mapped
    WASM_CHUNK_SHIFT = 16,    // a chunk is a WebAssembly page (refactor/34-wasm.md, section 4.4)
    WASM_CHUNK_BYTES = 1 << WASM_CHUNK_SHIFT,
};
#define WASM_SPACE_BYTES (UINT64_C(1) << 32) // the guest's address space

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

typedef struct WasmHighBand WasmHighBand;

typedef struct WasmSpace {
    GuestMemory memory;
    GuestPaged paged; // memory.window is its view
    uint64_t low, high;
    uint64_t brk_start, brk;
    const WasmCodeWatch *watch; // NULL: nobody
    void *watch_context;
    WasmHighBand *high_bands; // 64 MiB paged bands for 47-bit core layout (>= 4 GiB)
    size_t high_band_count, high_band_capacity;
    int full_64bit; // 1: use 47-bit core MmSpace layout (MM_ARENA / MM_ARENA_END)
} WasmSpace;

// Enables 47-bit core address layout (MM_ARENA..MM_ARENA_END) on this space so snapshots from
// 64-bit hosts (Linux, macOS Rosetta, Windows) restore natively and vice versa.
void wasm_space_enable_64bit(WasmSpace *space);
// Looks up the 64 MiB high-address band covering `guest` (>= 4 GiB) and returns its base and
// load/store tables for AOT inline caching. Returns 1 if found, 0 otherwise.
int wasm_space_find_high_band(const WasmSpace *space, uint64_t guest, uint64_t *base,
                              const uintptr_t **load, const uintptr_t **store);
// Returns info for the `index`-th allocated 64 MiB high band (for pre-populating AOT caches).
int wasm_space_high_band_at(const WasmSpace *space, size_t index, uint64_t *base,
                            const uintptr_t **load, const uintptr_t **store);

// `bytes` of fresh memory, zeroed and never touched: new pages of the module's memory (memory.grow),
// which a wasm memory gives zeroed, as the instance's shared memory must be (core/instance/instance.h,
// "Zeroed is empty"): a page then costs the browser nothing until something is put in it, where
// calloc's memset would touch every page. Never given back, as the module's memory never is. NULL
// when the memory cannot grow so far.
void *wasm_memory_fresh(size_t bytes);
// An empty space of WASM_SPACE_BYTES with the guest's pages of `page_size` bytes, its tables an ended
// process's (wasm_space_destroy) or fresh memory. 0 or -ENOMEM.
int wasm_space_init(WasmSpace *space, size_t page_size);
// Unmaps everything (execve): every chunk goes back to the pool.
void wasm_space_reset(WasmSpace *space);
// Unmaps everything and gives the tables back, with the region list, for the next process's space:
// a wasm memory never shrinks, so its pages are used again (memory.c, "The chunks").
void wasm_space_destroy(WasmSpace *space);
// The space as core/mm/mm.h changes it.
MmSpace wasm_space_view(WasmSpace *space);
// The main thread's stack of `size` bytes where the layout puts it, kept apart from the region list
// (GuestMemory.stack). The address, or a negative Linux errno.
int64_t wasm_space_map_stack(WasmSpace *space, uint64_t size);
// What a loader fills itself: `size` bytes, readable and writable and the space's own (it may write
// them through guest_memory_data), where the layout puts what the loader places (mm_place). The
// address, or a negative Linux errno.
int64_t wasm_space_reserve(WasmSpace *space, uint64_t size);

#endif
