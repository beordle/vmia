#include "core/task/pidfd.h"
#include "core/errno_map.h"
#include "core/fd/fd_events.h"
#include "core/fs/kernfs.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PIDFD_SIGNAL_THREAD = 1,
    PIDFD_SIGNAL_THREAD_GROUP = 2,
    PIDFD_SIGNAL_PROCESS_GROUP = 4,
};

typedef struct {
    Instance *instance;
    int32_t pid;       // canonical
    uint64_t identity; // the allocation of `pid` that is this process
    unsigned flags;    // KOPEN_RDWR and KOPEN_NONBLOCK
    uint8_t cloning;   // KERNEL_PIDFD_CLONING
    KernelWakeWatch watch;
} PidFile;

static const KernelFileOps pidfd_ops;

typedef enum { PID_RUNNING, PID_ENDED, PID_GONE } PidState;

static PidState state_of(const PidFile *file, KernelPidRecord *record) {
    KernelProcessTable *table = file->instance ? file->instance->processes : NULL;
    if (!table || kernel_ptable_get(table, file->pid, record) || record->identity != file->identity ||
        record->kind != KERNEL_PID_PROCESS)
        return PID_GONE;
    return record->state == KERNEL_PID_ZOMBIE ? PID_ENDED : PID_RUNNING;
}

static uint32_t pidfd_poll(void *object) {
    PidFile *file = object;
    // Armed before the look: an end after it notifies this process (core/event/wake.h).
    if (file->watch.point) kernel_wake_arm(file->instance->wake, file->watch.point);
    KernelPidRecord record;
    switch (state_of(file, &record)) {
    case PID_GONE: return GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_HUP;
    case PID_ENDED: return GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    default: return 0;
    }
}

static KernelWaiterQueue *pidfd_wait_queue(void *object, int for_write) {
    (void)for_write;
    PidFile *file = object;
    return file->watch.point ? &file->watch.queue : NULL;
}

// A pidfd has nothing to read or write, as Linux's.
static int64_t pidfd_read(void *object, void *buffer, size_t size, unsigned open_flags) {
    (void)object, (void)buffer, (void)size, (void)open_flags;
    return -LINUX_EINVAL;
}

static int pidfd_get_flags(void *object) { return (int)((PidFile *)object)->flags; }

static int pidfd_set_flags(void *object, unsigned flags) {
    PidFile *file = object;
    file->flags = KOPEN_RDWR | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int pidfd_stat(void *object, KernelStat *out) {
    *out = (KernelStat){.ino = (uint64_t)(uintptr_t)object, .mode = 0600u, .nlink = 1, .blksize = 4096};
    return 0;
}

static int pidfd_describe(void *object, char *out, size_t cap) {
    (void)object;
    return kernel_file_anon_name("pidfd", out, cap);
}

// Linux's pidfd_show_fdinfo: the process's pid as `observer` sees it, 0 when it is outside the
// observer's pid namespace, -1 once it is reaped (a zombie still has its pid). NSpid shows only the
// observer's level.
static int pidfd_fdinfo(void *object, int32_t observer, char *out, size_t cap) {
    const PidFile *file = object;
    KernelPidRecord record;
    int32_t pid = -1;
    if (state_of(file, &record) != PID_GONE)
        pid = kernel_ptable_pid_visible(file->instance->processes, observer, file->pid);
    int size = snprintf(out, cap, "Pid:\t%d\nNSpid:\t%d\n", (int)pid, (int)pid);
    return size < 0 || (size_t)size >= cap ? -LINUX_EOVERFLOW : 0;
}

// Its pid, identity and flags (KOPEN_NONBLOCK, KERNEL_PIDFD_CLONING: a fork handoff's copy).
static void put_record(const PidFile *file, SnapshotWriter *out) {
    snapshot_put_u32(out, (uint32_t)file->pid);
    snapshot_put_u64(out, file->identity);
    snapshot_put_u32(out, (file->flags & KOPEN_NONBLOCK) | (file->cloning ? KERNEL_PIDFD_CLONING : 0));
}

static int get_record(Instance *instance, SnapshotReader *in, GuestFdResource *out) {
    int32_t pid = (int32_t)snapshot_get_u32(in);
    uint64_t identity = snapshot_get_u64(in);
    unsigned flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    if (pid <= 0 || (flags & ~(unsigned)(KOPEN_NONBLOCK | KERNEL_PIDFD_CLONING))) return -LINUX_EINVAL;
    return kernel_pidfd_create(instance, pid, identity, flags, out);
}

// The child of the clone that made it has no such descriptor: it closes there. Its queue is its
// KernelWakeWatch's, which kernel_wake_forked makes new.
static int pidfd_after_fork(void *object, int in_child) {
    const PidFile *file = object;
    return in_child && file->cloning ? -LINUX_EBADF : 0;
}

static int pidfd_snapshot(void *object, SnapshotWriter *out) {
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_PIDFD);
    put_record(object, out);
    return out->error;
}

static void pidfd_close(void *object) {
    PidFile *file = object;
    if (file->watch.point) kernel_wake_unwatch(file->instance->wake, &file->watch);
    free(file);
}

static const KernelFileOps pidfd_ops = {
    .scope = KSCOPE_PROCESS, .after_fork = pidfd_after_fork, .no_stream_write = 1, .read = pidfd_read,
    .poll_mask = pidfd_poll, .wait_queue = pidfd_wait_queue,
    .get_flags = pidfd_get_flags, .set_flags = pidfd_set_flags, .stat = pidfd_stat, .describe = pidfd_describe,
    .fdinfo = pidfd_fdinfo,
    .snapshot = pidfd_snapshot, .close = pidfd_close,
};

int kernel_pidfd_create(Instance *instance, int32_t pid, uint64_t identity, unsigned flags, GuestFdResource *out) {
    PidFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (PidFile){.instance = instance, .pid = pid, .identity = identity,
                      .flags = KOPEN_RDWR | (flags & KOPEN_NONBLOCK), .cloning = !!(flags & KERNEL_PIDFD_CLONING)};
    if (instance && instance->wake && instance->process_exits)
        kernel_wake_watch(instance->wake, &file->watch, instance->process_exits);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &pidfd_ops};
    return 0;
}

int kernel_pidfd_is_resource(const GuestFdResource *resource) { return resource->ops == &pidfd_ops; }

void kernel_pidfd_cloned(const GuestFdResource *resource) {
    if (resource && kernel_pidfd_is_resource(resource)) ((PidFile *)resource->metadata)->cloning = 0;
}

int64_t kernel_pidfd_open(KernelTask *task, GuestFdTable *files, int64_t pid, uint64_t flags) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return -LINUX_ENOSYS;
    // PIDFD_THREAD (O_EXCL), a pidfd of one thread, is not offered.
    if (flags & ~(uint64_t)KERNEL_PIDFD_NONBLOCK) return -LINUX_EINVAL;
    if ((int32_t)pid != pid || pid <= 0) return -LINUX_EINVAL;
    int32_t canonical = kernel_ptable_pid_resolve(table, process->pid, (int32_t)pid);
    KernelPidRecord record;
    if (!canonical || kernel_ptable_get(table, canonical, &record)) return -LINUX_ESRCH;
    // A thread other than its group's leader has no pidfd of its own (PIDFD_THREAD is not offered).
    if (record.kind != KERNEL_PID_PROCESS) return -LINUX_EINVAL;
    GuestFdResource resource;
    int error = kernel_pidfd_create(process->instance, canonical, record.identity, (unsigned)flags, &resource);
    if (error) return error;
    return guest_fd_add(files, resource, GUEST_FD_CLOEXEC);
}

int kernel_pidfd_target(const GuestFdTable *files, int fd, int32_t *pid, int *nonblock) {
    GuestFileDescription *description;
    int error = guest_fd_use(files, fd, &description);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(description);
    if (kernel_pidfd_is_resource(resource)) {
        const PidFile *file = resource->metadata;
        KernelPidRecord record;
        *pid = state_of(file, &record) == PID_GONE ? 0 : file->pid;
        *nonblock = !!(file->flags & KOPEN_NONBLOCK);
    } else {
        error = -LINUX_EBADF;
    }
    guest_file_release(description);
    return error;
}

// The process `resource` names, canonical: a pidfd's, or an open /proc/PID directory's, by the id
// it was opened by. 0 or a negative errno.
static int named_process(KernelProcessTable *table, int32_t caller, const GuestFdResource *resource, int32_t *pid) {
    if (kernel_pidfd_is_resource(resource)) {
        const PidFile *file = resource->metadata;
        KernelPidRecord record;
        if (state_of(file, &record) == PID_GONE) return -LINUX_ESRCH;
        *pid = file->pid;
        return 0;
    }
    int32_t opened = kernel_procfs_process_directory(resource);
    if (!opened) return -LINUX_EBADF;
    *pid = kernel_ptable_pid_resolve(table, caller, opened);
    return *pid ? 0 : -LINUX_ESRCH;
}

int64_t kernel_pidfd_send_signal(KernelTask *task, const GuestFdTable *files, int64_t fd, uint64_t signal,
                                 uint64_t info, uint64_t flags) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return -LINUX_ENOSYS;
    const uint64_t scopes = PIDFD_SIGNAL_THREAD | PIDFD_SIGNAL_THREAD_GROUP | PIDFD_SIGNAL_PROCESS_GROUP;
    // At most one scope.
    if ((flags & ~scopes) || (flags & (flags - 1))) return -LINUX_EINVAL;
    GuestFileDescription *description;
    int error = guest_fd_use(files, (int)fd, &description);
    if (error) return error;
    int32_t canonical;
    error = named_process(table, process->pid, guest_file_resource(description), &canonical);
    guest_file_release(description);
    if (error) return error;
    // A process outside the caller's pid namespace (Linux's access_pidfd_pidns).
    if (!kernel_ptable_pid_visible(table, process->pid, canonical)) return -LINUX_EINVAL;
    KernelSignalScope scope = flags == PIDFD_SIGNAL_THREAD           ? KERNEL_SIGNAL_TO_THREAD
                              : flags == PIDFD_SIGNAL_PROCESS_GROUP ? KERNEL_SIGNAL_TO_GROUP
                                                                     : KERNEL_SIGNAL_TO_PROCESS;
    return kernel_signal_pid(task, canonical, scope, signal, info);
}

int kernel_pidfd_handoff_put(const GuestFdResource *resource, SnapshotWriter *out) {
    if (!kernel_pidfd_is_resource(resource)) return 0;
    put_record(resource->metadata, out);
    return out->error ? out->error : 1;
}

int kernel_pidfd_handoff_get(Instance *instance, SnapshotReader *in, GuestFdResource *out) {
    return get_record(instance, in, out);
}

static int pidfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    // The identities are the snapshot's (core/snapshot/snapshot_process_table.h): a process the
    // snapshot does not hold reads as gone.
    return get_record(restore->process ? restore->process->instance : NULL, in, out);
}

const KernelSnapshotFileKind kernel_pidfd_snapshot_kind = {KERNEL_SNAPSHOT_FILE_PIDFD, 0, pidfd_restore, NULL};
