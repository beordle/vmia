// /proc/PID/mem (core/fs/proc_mem.h).

#include "core/fs/proc_mem.h"

#include "core/abi_wire.h"
#include "core/linux_errno.h"
#include "core/fd/shared_status.h"
#include "core/task/ptrace.h"
#include "core/task/remote.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// The open file: its description (flags, position, and what it is: the process and its address
// space, kernel_ptable_space) is the process's until another process holds it, then the
// instance's (core/fd/shared_status.h), so that a fork child moves the parent's position as on Linux.
typedef struct {
    KernelSharedStatus status;
    const void *fs; // the procfs it was opened in, which makes it again in another process
    uint64_t ino;
    uint32_t uid, gid;
} ProcMem;

static uint64_t identity_of(int32_t pid, uint32_t space) { return (uint64_t)space << 32 | (uint32_t)pid; }
static int32_t pid_of(const ProcMem *mem) { return (int32_t)(uint32_t)kernel_shared_status_identity(&mem->status); }
static uint32_t space_of(const ProcMem *mem) { return (uint32_t)(kernel_shared_status_identity(&mem->status) >> 32); }

static struct Instance *current_instance(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

// What a read or write of `length` bytes at `address` gives, as Linux's mem_rw (FOLL_FORCE): the
// bytes done; 0 once the address space is gone; EIO when none could be.
static int64_t move(ProcMem *mem, uint64_t address, void *buffer, size_t length, int write) {
    KernelTask *task = kernel_current;
    if (!task) return -LINUX_EIO;
    if (!length) return 0;
    int32_t pid = pid_of(mem);
    uint32_t space = space_of(mem);
    int64_t done = write ? kernel_remote_write(task, pid, space, address, buffer, length, 1)
                         : kernel_remote_read(task, pid, space, address, buffer, length, 1);
    if (done == -LINUX_ESRCH) return 0;
    if (done == -LINUX_EINTR) return -LINUX_ERESTARTNOINTR; // nothing was asked yet: it starts again
    return done ? done : -LINUX_EIO;
}

static int64_t at_position(ProcMem *mem, void *buffer, size_t length, int write) {
    uint64_t position = kernel_shared_status_position(&mem->status);
    int64_t done = move(mem, position, buffer, length, write);
    if (done > 0) kernel_shared_status_set_position(&mem->status, position + (uint64_t)done);
    return done;
}

static int64_t mem_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    return at_position(object, buffer, length, 0);
}

static int64_t mem_write(void *object, const void *buffer, size_t length, unsigned flags) {
    (void)flags;
    return at_position(object, (void *)(uintptr_t)buffer, length, 1);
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
    uint64_t position = kernel_shared_status_position(&mem->status);
    if (whence == 0) position = (uint64_t)offset;
    else if (whence == 1) position += (uint64_t)offset;
    else return -LINUX_EINVAL;
    kernel_shared_status_set_position(&mem->status, position);
    return (int64_t)position;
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

static int mem_get_flags(void *object) { return (int)kernel_shared_status_flags(&((ProcMem *)object)->status); }

static int mem_set_flags(void *object, unsigned flags) {
    kernel_shared_status_set_flags(&((ProcMem *)object)->status, KOPEN_NONBLOCK, flags);
    return 0;
}

static int mem_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    *identity = 0; // the description's: the process and its address space (kernel_proc_mem_adopt)
    return kernel_shared_status_share(&((ProcMem *)object)->status, current_instance(), create, id);
}

static void mem_description_created(void *object, GuestFileDescription *file) {
    kernel_shared_status_created(&((ProcMem *)object)->status, file);
}

static int mem_fork_prepare(void *object, int32_t child, int undo) {
    return kernel_shared_status_fork_prepare(&((ProcMem *)object)->status, current_instance(), child, undo);
}

// The child's copy names the instance's description already (mem_fork_prepare).
static int mem_after_fork(void *object, int in_child) {
    (void)object, (void)in_child;
    return 0;
}

static int mem_snapshot(void *object, struct SnapshotWriter *out) {
    (void)object, (void)out;
    return -LINUX_ENOTSUP; // another process's memory, which a restore would not have
}

static void mem_close(void *object) {
    ProcMem *mem = object;
    kernel_shared_status_close(&mem->status);
    free(mem);
}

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
    .share = mem_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .description_created = mem_description_created,
    .fork_prepare = mem_fork_prepare,
    .after_fork = mem_after_fork,
    .snapshot = mem_snapshot,
    .close = mem_close,
};

int kernel_proc_mem_open(const void *fs, int32_t pid, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t kflags,
                         KernelOpened *out) {
    KernelTask *task = kernel_current;
    KernelProcessTable *table = task ? kernel_process_table(task->process) : NULL;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (!table) return -LINUX_ENOENT;
    // As mem_open: PTRACE_MODE_ATTACH_FSCREDS, but for the process itself.
    if (pid != task->process->pid) {
        int error = kernel_ptrace_may_access(task, pid, KERNEL_PTRACE_FSCREDS);
        if (error) return error == -LINUX_ESRCH ? -LINUX_ENOENT : -LINUX_EACCES;
    }
    uint64_t identity;
    uint32_t space;
    if (kernel_ptable_space(table, pid, &identity, &space)) return -LINUX_ENOENT;
    ProcMem *mem = malloc(sizeof(*mem));
    if (!mem) return -LINUX_ENOMEM;
    *mem = (ProcMem){.fs = fs, .ino = ino, .uid = uid, .gid = gid};
    kernel_shared_status_init(&mem->status, (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND)),
                              identity_of(pid, space));
    *out = (KernelOpened){.resource = {.metadata = mem, .kind = GUEST_FILE_KERNEL, .ops = &mem_ops}};
    return 0;
}

int32_t kernel_proc_mem_adopt(const void *fs, struct Instance *instance, KernelObjectId id, GuestFdResource *out) {
    ProcMem *mem = calloc(1, sizeof(*mem));
    if (!mem) return -LINUX_ENOMEM;
    mem->fs = fs;
    int error = kernel_shared_status_adopt(&mem->status, instance, id);
    if (error) {
        free(mem);
        return error;
    }
    *out = (GuestFdResource){.metadata = mem, .kind = GUEST_FILE_KERNEL, .ops = &mem_ops};
    return pid_of(mem);
}

int kernel_proc_mem_of(const GuestFdResource *file, const void *fs) {
    return file->ops == &mem_ops && ((const ProcMem *)file->metadata)->fs == fs;
}

void kernel_proc_mem_owner(const GuestFdResource *file, uint64_t ino, uint32_t uid, uint32_t gid) {
    ProcMem *mem = file->metadata;
    mem->ino = ino;
    mem->uid = uid;
    mem->gid = gid;
}
