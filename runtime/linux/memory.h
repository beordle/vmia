#ifndef ELF_RUNTIME_LINUX_MEMORY_H
#define ELF_RUNTIME_LINUX_MEMORY_H

// Guest memory on a Linux host. Guest addresses are host addresses: every guest mapping is a
// host mapping at the same address, inside the guest window [low, high) that the native engine
// leaves to the guest (linux/native.h). The host changes the mapping first and then records it
// in GuestMemory (core/mm.h), so the kernel layer sees exactly what is mapped.
//
// Callers hold the process's memory lock.

#include "../core/guest.h"

typedef struct {
    GuestMemory memory;
    uint64_t low, high;
    uint64_t brk_start, brk;
} LinuxAddressSpace;

void linux_memory_init(LinuxAddressSpace *space, uint64_t low, uint64_t high);

// mmap(2) with the Linux x86-64 argument layout. host_fd is the host descriptor behind args[4]
// for a file mapping, or -1.
int64_t linux_memory_map(LinuxAddressSpace *space, const uint64_t args[6], int host_fd);
int linux_memory_unmap(LinuxAddressSpace *space, uint64_t start, uint64_t size);
int linux_memory_protect(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t protection);
int64_t linux_memory_remap(LinuxAddressSpace *space, const uint64_t args[6]);
int linux_memory_advise(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t advice);
uint64_t linux_memory_brk(LinuxAddressSpace *space, uint64_t request);

// Maps the main thread's stack, `size` bytes read-write, as high as possible in the window, and
// records it as GuestMemory.stack. Returns the lowest address or a negative Linux errno.
int64_t linux_memory_map_stack(LinuxAddressSpace *space, uint64_t size);

// Maps [start, start + size) read-write for the loader: at exactly `start` when `fixed`, else at
// `start` if that range is free (0: no preference) and otherwise as high as possible in the
// window. Returns the address or a negative Linux errno.
int64_t linux_memory_reserve(LinuxAddressSpace *space, uint64_t start, uint64_t size, int fixed);

#endif
