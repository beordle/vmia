#ifndef VMIA_LINUX_MEMORY_H
#define VMIA_LINUX_MEMORY_H

#include "../core/guest.h"
#include "../../core/mm/pager.h"

#define LINUX_GUEST_ARENA_SIZE (UINT64_C(1) << 32)
#define LINUX_GUEST_IMAGE_SIZE (LINUX_GUEST_ARENA_SIZE / 2)
#define LINUX_GUEST_HEAP_SIZE (UINT64_C(64) << 20)

typedef struct {
    GuestMemory guest;
    uintptr_t base, brk;
    GuestPager pager;
} LinuxMemory;

uintptr_t linux_memory_reserve(void);
int linux_memory_reserve_at(uintptr_t base);
void linux_memory_init(LinuxMemory *memory, uintptr_t base, size_t page);
void linux_memory_reset(LinuxMemory *memory);
int linux_memory_load(LinuxMemory *memory, const unsigned char *data, ElfImage *elf,
                      GuestAddress *bias);
int64_t linux_memory_map(LinuxMemory *memory, const uint64_t args[6], int host_fd,
                         const unsigned char *bytes, size_t size, uint64_t archive_inode);
int linux_memory_map_snapshot(LinuxMemory *memory, GuestRegion region, int fd, uint64_t offset);
int linux_memory_enable_pager(LinuxMemory *memory);
int64_t linux_memory_protect(LinuxMemory *memory, uint64_t addr, uint64_t size, uint64_t prot);
int64_t linux_memory_unmap(LinuxMemory *memory, uint64_t addr, uint64_t size);
uint64_t linux_memory_brk(LinuxMemory *memory, uint64_t addr);

#endif
