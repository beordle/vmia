#ifndef VMIA_DARWIN_MEMORY_X86_64_H
#define VMIA_DARWIN_MEMORY_X86_64_H

#include "core/mm/mm.h"

typedef struct {
    MmSpace space;
    uint64_t heap_start;
    uint64_t brk;
    uint64_t user_limit;
    uint64_t fixed_start;
    size_t fixed_size;
} DarwinX86Memory;

int darwin_x86_memory_init(DarwinX86Memory *address_space, GuestMemory *memory);
void darwin_x86_memory_destroy(DarwinX86Memory *address_space);
struct KernelTask;
typedef enum {
    DARWIN_PRIVATE_UNHANDLED,
    DARWIN_PRIVATE_COPIED,
    DARWIN_PRIVATE_ALREADY_WRITABLE,
} DarwinPrivateFault;
DarwinPrivateFault darwin_x86_private_write_fault(struct KernelTask *task, uint64_t address);
int darwin_x86_watch_protect(uint64_t page, size_t size, int writable);
int darwin_x86_mmap_noreplace_collision(const DarwinX86Memory *address_space, const uint64_t args[6]);
int64_t darwin_x86_memory_call(DarwinX86Memory *address_space, const GuestFdTable *files,
                              GuestOperation op, const uint64_t args[6]);

#endif
