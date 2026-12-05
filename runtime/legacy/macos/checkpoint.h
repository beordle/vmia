#ifndef VMIA_DARWIN_CHECKPOINT_H
#define VMIA_DARWIN_CHECKPOINT_H

#include "../arch/guest_registers.h"
#include "../core/guest.h"
#include "../core/vfs.h"
#include "checkpoint_pager_stats.h"

typedef struct {
    uint64_t device, inode, size, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
} DarwinCheckpointIdentity;

typedef struct {
    AArch64GuestRegisters registers;
    uint64_t vdso, image_base, image_size, brk, signal_mask;
    uint64_t rlimits[16][2];
    uint32_t stdio_mask, umask, cmdline_len;
    char exe_path[KERNEL_VFS_PATH_MAX];
    char cmdline[sizeof(((KernelVfs *)0)->cmdline)];
} DarwinCheckpointState;

int darwin_checkpoint_identity(int elf, DarwinCheckpointIdentity *identity);
int darwin_checkpoint_reserve(void);
int darwin_checkpoint_reserve_saved(uint64_t base);
uint64_t darwin_checkpoint_arena_base(void);
int darwin_checkpoint_arena_active(void);
int darwin_checkpoint_contains(uint64_t address, uint64_t size);
void *darwin_checkpoint_allocate(size_t size, int protection);
void *darwin_checkpoint_allocate_guest(const GuestMemory *memory, size_t size, int protection);
void darwin_checkpoint_extend(uint64_t end);
int darwin_checkpoint_fault(uint64_t address, unsigned required, int retry);
void darwin_checkpoint_forget(uint64_t start, size_t size);
int darwin_checkpoint_begin_session_pager(GuestMemory *);
int darwin_checkpoint_map_session(int fd, void *address, GuestRegion, uint64_t offset, int in_arena, int eager);
int darwin_checkpoint_pager_stats(DarwinPagerStats *stats);
int darwin_checkpoint_save(int fd, const DarwinCheckpointIdentity *identity,
                           const GuestMemory *memory, const DarwinCheckpointState *state);
int darwin_checkpoint_restore(int fd, const DarwinCheckpointIdentity *identity,
                              GuestMemory *memory, DarwinCheckpointState *state);

#endif
