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
    // The process can be snapshotted (snapshot_gate.h): its stack goes in the arena, where a restore
    // finds it free (program_x86_64.c). Its worker's to set, after darwin_x86_memory_init.
    int snapshots;
    // Set while kernel_image_load maps an ELF image: private file mappings use native MAP_PRIVATE
    // (hardware COW) instead of live-file MAP_SHARED+VM_PROT_COPY emulation so loader .bss zeroing
    // and data-segment writes do not fault into the private-write signal path.
    int loading_image;
    // Why the program did not load, when what is said needs addresses (program_x86_64.c).
    char failure[160];
} DarwinX86Memory;

// The guest's addresses below 4 GiB, which the x86_64 slice reserves as it starts (memory_x86_64.c).
// darwin_x86_low_claim: [start, start + size) holds nothing of the host's but that reservation, and
// is made all reservation, for a MAP_FIXED to replace; else -LINUX_EEXIST, with nothing changed.
// darwin_x86_low_release: what was mapped there goes, back to the reservation inside it (unmapped
// outside). darwin_x86_low_holder: the first host region in [start, start + size) that is not the
// reservation, -1 when there is none.
int darwin_x86_low_claim(uint64_t start, uint64_t size);
void darwin_x86_low_release(uint64_t start, uint64_t size);
int darwin_x86_low_holder(uint64_t start, uint64_t size, uint64_t *holder_start, uint64_t *holder_end,
                          unsigned *tag);

int darwin_x86_memory_init(DarwinX86Memory *address_space, GuestMemory *memory);
void darwin_x86_memory_destroy(DarwinX86Memory *address_space);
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
// The whole of the guest's address space, as a fixed mapping sees it: what a snapshot is taken and
// restored through (core/snapshot/snapshot.h), at the guest's own addresses.
MmSpace darwin_x86_memory_view(const DarwinX86Memory *address_space);
int darwin_x86_mmap_noreplace_collision(const DarwinX86Memory *address_space, const uint64_t args[6]);
// mmap, mremap and brk of the guest (HostMem, core/host.h), in the places of its address space
// each kind of mapping goes; the other mapping calls are core/mm's on darwin_x86_memory_view.
int64_t darwin_x86_map(DarwinX86Memory *address_space, const GuestFdTable *files, const uint64_t args[6]);
int64_t darwin_x86_remap(DarwinX86Memory *address_space, const uint64_t args[6]);
uint64_t darwin_x86_brk(DarwinX86Memory *address_space, uint64_t address);

#endif
