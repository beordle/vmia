// /proc/PID/mem (core/fs/proc_mem.h).

#include "core/fs/proc_mem.h"

#include "core/abi_wire.h"
#include "core/errno_map.h"
#include "core/task/ptrace.h"
#include "core/task/remote.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    int32_t pid;
    uint32_t space;    // the address space it names (kernel_ptable_space)
    uint64_t ino;
    uint32_t uid, gid;
    unsigned flags;    // KOPEN_*: the access mode and status flags
    uint64_t position; // an address: all of them are offsets, as Linux's FMODE_UNSIGNED_OFFSET
} ProcMem;

// What a read or write of `length` bytes at `address` gives, as Linux's mem_rw: the bytes done; 0
// once the address space is gone; EIO when none could be.
static int64_t move(ProcMem *mem, uint64_t address, void *buffer, size_t length, int write) {
    KernelTask *task = kernel_current;
    if (!task) return -LINUX_EIO;
    if (!length) return 0;
    int64_t done = write ? kernel_remote_write(task, mem->pid, mem->space, address, buffer, length, 1)
                         : kernel_remote_read(task, mem->pid, mem->space, address, buffer, length);
    if (done == -LINUX_ESRCH) return 0;
    if (done == -LINUX_EINTR) return -LINUX_ERESTARTNOINTR; // nothing was asked yet: it starts again
    return done ? done : -LINUX_EIO;
}

static int64_t mem_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    ProcMem *mem = object;
    int64_t done = move(mem, mem->position, buffer, length, 0);
    if (done > 0) mem->position += (uint64_t)done;
    return done;
}

static int64_t mem_write(void *object, const void *buffer, size_t length, unsigned flags) {
    (void)flags;
    ProcMem *mem = object;
    int64_t done = move(mem, mem->position, (void *)(uintptr_t)buffer, length, 1);
    if (done > 0) mem->position += (uint64_t)done;
    return done;
}

static int64_t mem_pread(void *object, void *buffer, size_t length, int64_t offset) {
    return move(object, (uint64_t)offset, buffer, length, 0);
}

static int64_t mem_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    return move(object, (uint64_t)offset, (void *)(uintptr_t)buffer, length, 1);
}

// As Linux's mem_lseek: SEEK_SET and SEEK_CUR, to any address.
static int64_t mem_lseek(void *object, int64_t offset, int whence) {
    ProcMem *mem = object;
    if (whence == 0) mem->position = (uint64_t)offset;
    else if (whence == 1) mem->position += (uint64_t)offset;
    else return -LINUX_EINVAL;
    return (int64_t)mem->position;
}

static int mem_stat(void *object, KernelStat *out) {
    const ProcMem *mem = object;
    *out = (KernelStat){.ino = mem->ino, .mode = 0100600u, .nlink = 1, .uid = mem->uid, .gid = mem->gid,
                        .blksize = 4096};
    return 0;
}

static int mem_statfs(void *object, KernelStatfs *out) {
    (void)object;
    *out = (KernelStatfs){.f_type = LINUX_PROC_SUPER_MAGIC, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}

static int mem_get_flags(void *object) { return (int)((ProcMem *)object)->flags; }

static int mem_set_flags(void *object, unsigned flags) {
    ProcMem *mem = object;
    mem->flags = (mem->flags & ~KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

// The copy a fork child has names the same process and address space: nothing to make again.
static int mem_after_fork(void *object, int in_child) {
    (void)object, (void)in_child;
    return 0;
}

static int mem_snapshot(void *object, struct SnapshotWriter *out) {
    (void)object, (void)out;
    return -LINUX_ENOTSUP; // another process's memory, which a restore would not have
}

static void mem_close(void *object) { free(object); }

static const KernelFileOps mem_ops = {
    .scope = KSCOPE_PROCESS,
    .read = mem_read,
    .write = mem_write,
    .pread = mem_pread,
    .pwrite = mem_pwrite,
    .lseek = mem_lseek,
    .stat = mem_stat,
    .statfs = mem_statfs,
    .get_flags = mem_get_flags,
    .set_flags = mem_set_flags,
    .after_fork = mem_after_fork,
    .snapshot = mem_snapshot,
    .close = mem_close,
};

int kernel_proc_mem_open(int32_t pid, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t kflags, KernelOpened *out) {
    KernelTask *task = kernel_current;
    KernelProcessTable *table = task ? kernel_process_table(task->process) : NULL;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (!table) return -LINUX_ENOENT;
    // As mem_open: PTRACE_MODE_ATTACH, but for the process itself.
    if (pid != task->process->pid) {
        int error = kernel_ptrace_may_access(task, pid);
        if (error) return error == -LINUX_ESRCH ? -LINUX_ENOENT : -LINUX_EACCES;
    }
    uint64_t identity;
    uint32_t space;
    if (kernel_ptable_space(table, pid, &identity, &space)) return -LINUX_ENOENT;
    ProcMem *mem = malloc(sizeof(*mem));
    if (!mem) return -LINUX_ENOMEM;
    *mem = (ProcMem){.pid = pid, .space = space, .ino = ino, .uid = uid, .gid = gid,
                     .flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND))};
    *out = (KernelOpened){.resource = {.metadata = mem, .kind = GUEST_FILE_KERNEL, .ops = &mem_ops}};
    return 0;
}
