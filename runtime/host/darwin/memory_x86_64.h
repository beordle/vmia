#ifndef VMIA_DARWIN_MEMORY_X86_64_H
#define VMIA_DARWIN_MEMORY_X86_64_H

#include "core/mm/mm.h"

// The x86-64 worker's guest address space: guest addresses are host addresses, laid out as core
// lays out every worker's (core/mm/mm.h), so that a snapshot taken here restores on Linux and
// Windows and theirs here. The program's heap (brk) is [brk_start, brk).
typedef struct {
    MmSpace space;
    uint64_t brk_start;
    uint64_t brk;
} DarwinX86Memory;

// An empty space over `memory`. 0, or -LINUX_ENOMEM where the host's address space ends before the arena.
int darwin_x86_memory_init(DarwinX86Memory *address_space, GuestMemory *memory);
// Unmaps all of the guest's memory, and empties `memory`.
void darwin_x86_memory_destroy(DarwinX86Memory *address_space);
// The main thread's stack of `size` bytes, where the layout puts it (the top of the arena), kept as
// GuestMemory.stack. Its address, or a negative Linux errno.
int64_t darwin_x86_memory_map_stack(DarwinX86Memory *address_space, uint64_t size);
struct KernelTask;
typedef enum {
    DARWIN_PRIVATE_UNHANDLED,
    DARWIN_PRIVATE_COPIED,
    DARWIN_PRIVATE_ALREADY_WRITABLE,
} DarwinPrivateFault;
// A write fault at `address` of `task`, with the mappings kept as they are (the caller holds what
// DarwinX86ShadowHost.lock_memory takes).
DarwinPrivateFault darwin_x86_private_write_fault(struct KernelTask *task, uint64_t address);
int darwin_x86_watch_protect(uint64_t page, size_t size, int writable);
int darwin_x86_mmap_noreplace_collision(const DarwinX86Memory *address_space, const uint64_t args[6]);
int64_t darwin_x86_memory_call(DarwinX86Memory *address_space, const GuestFdTable *files,
                              GuestOperation op, const uint64_t args[6]);

#endif
