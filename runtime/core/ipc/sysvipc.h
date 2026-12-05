#ifndef ELF_RUNTIME_CORE_SYSVIPC_H
#define ELF_RUNTIME_CORE_SYSVIPC_H

#include "core/guest.h"
#include <stddef.h>
#include <stdint.h>

// Sub-operation codes matching Linux AArch64 syscall numbers minus 186.
enum {
    SYSV_OP_MSGGET     = 0,
    SYSV_OP_MSGCTL     = 1,
    SYSV_OP_MSGRCV     = 2,
    SYSV_OP_MSGSND     = 3,
    SYSV_OP_SEMGET     = 4,
    SYSV_OP_SEMCTL     = 5,
    SYSV_OP_SEMTIMEDOP = 6,
    SYSV_OP_SEMOP      = 7,
    SYSV_OP_SHMGET     = 8,
    SYSV_OP_SHMCTL     = 9,
    SYSV_OP_SHMAT      = 10,
    SYSV_OP_SHMDT      = 11,
};

typedef struct {
    GuestMemory *memory;
    int (*open_backing)(size_t total_size);
    void (*unlock)(void);
    void (*lock)(void);
    int (*map_add)(uint64_t addr, uint64_t size, unsigned perms);
    int (*map_remove)(uint64_t addr, uint64_t size);
    // Used by checkpoint-capable workers to keep attachments in the guest address window.
    int64_t (*map_shared)(size_t size, unsigned perms, int fd, uint64_t offset);
    int (*unmap_shared)(uint64_t addr, uint64_t size);
} KernelSysvIpcHost;

struct SnapshotWriter;
struct SnapshotReader;
struct MmSource;

int kernel_sysvipc_snapshot_save(struct SnapshotWriter *out);
int kernel_sysvipc_snapshot_restore(const KernelSysvIpcHost *host, struct SnapshotReader *in,
                                    uint64_t low, uint64_t high);
// Describes or remaps a region belonging to a saved attachment, including mprotect splits.
int kernel_sysvipc_snapshot_source(const GuestRegion *region, struct MmSource *source, uint64_t *offset);


// Dispatch a Linux System V IPC syscall (`op` = SYSV_OP_*).
int64_t kernel_sysvipc_op(const KernelSysvIpcHost *host, uint64_t op, const uint64_t args[5]);

// Detach process-local shared memory attachments on execve (decrements shm_nattch).
void kernel_sysvipc_on_exec(void);

// Account for inherited shared memory attachments in a forked child.
void kernel_sysvipc_after_fork(void);

#endif
