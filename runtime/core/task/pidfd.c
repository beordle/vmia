#include "core/task/pidfd.h"
#include "core/abi_wire.h"
#include "core/linux_errno.h"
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
    int32_t pid;       // canonical: the process's, or with `thread` the thread's
    uint64_t identity; // the allocation of `pid` that is this process or thread
    unsigned flags;    // KOPEN_RDWR, KOPEN_NONBLOCK, and KERNEL_PIDFD_THREAD (O_EXCL) with `thread`
    uint8_t thread;    // PIDFD_THREAD: names one thread, not its process
    uint8_t cloning;   // KERNEL_PIDFD_CLONING
    KernelWakeWatch watch;
} PidFile;

static const KernelFileOps pidfd_ops;

typedef enum { PID_RUNNING, PID_ENDED, PID_GONE } PidState;

// Linux's pidfd_poll: a process has ended once all its threads have (a zombie); a thread once it
// has, which for its group's first thread may be before the others (leader_exited), and other
// threads are gone as they end.
static PidState state_of(const PidFile *file, KernelPidRecord *record) {
    KernelProcessTable *table = file->instance ? file->instance->processes : NULL;
    if (!table || kernel_ptable_get(table, file->pid, record) || record->identity != file->identity)
        return PID_GONE;
    if (record->kind != KERNEL_PID_PROCESS) return file->thread ? PID_RUNNING : PID_GONE;
    if (record->state == KERNEL_PID_ZOMBIE || (file->thread && record->leader_exited)) return PID_ENDED;
    return PID_RUNNING;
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

static unsigned open_flags(int thread, unsigned flags) {
    return KOPEN_RDWR | (flags & KOPEN_NONBLOCK) | (thread ? KERNEL_PIDFD_THREAD : 0);
}

static int pidfd_set_flags(void *object, unsigned flags) {
    PidFile *file = object;
    file->flags = open_flags(file->thread, flags);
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

// PIDFD_GET_INFO (Linux's pidfd_info), as the calling thread sees the process or thread: its ids
// and its credentials, which Linux gives whatever the mask asks (PIDFD_INFO_PID and _CREDS), or,
// once it is reaped and only when asked (PIDFD_INFO_EXIT), how it ended, if the table kept it
// (KernelPidExit). EREMOTE for one outside the caller's pid namespace. No cgroup id: the instance
// has no cgroups. A thread's end is not kept.
static int64_t pidfd_info(const PidFile *file, LinuxPidfdInfo *info) {
    uint64_t mask = info->mask;
    *info = (LinuxPidfdInfo){0};
    KernelTask *caller = kernel_current;
    KernelProcessTable *table = file->instance ? file->instance->processes : NULL;
    if (!table || !caller) return -LINUX_ESRCH;
    int32_t observer = caller->process->pid;
    KernelPidView view;
    if (kernel_ptable_view(table, file->pid, &view) || view.task.identity != file->identity) {
        int32_t status;
        int kept = file->thread ? -LINUX_ESRCH : kernel_ptable_reaped_status(table, observer, file->identity, &status);
        if (kept == -LINUX_EREMOTE) return kept;
        if (!(mask & LINUX_PIDFD_INFO_EXIT)) return -LINUX_ESRCH;
        if (!kept) {
            info->mask = LINUX_PIDFD_INFO_EXIT;
            info->exit_code = status;
        }
        return 0;
    }
    const KernelCredentials *cred = &view.task.cred;
    info->pid = (uint32_t)kernel_ptable_pid_visible(table, observer, view.task.id);
    // Outside the caller's pid namespace: EREMOTE, as Linux 6.18.14 and 6.19.10 on (before, ESRCH).
    if (!info->pid) return -LINUX_EREMOTE;
    info->tgid = (uint32_t)kernel_ptable_pid_visible(table, observer, view.process.id);
    info->ppid = view.process.parent ? (uint32_t)kernel_ptable_pid_visible(table, observer, view.process.parent) : 0;
    // Its parent is outside, and it is no namespace's first process.
    if (!info->tgid || (!info->ppid && info->pid != 1)) return -LINUX_ESRCH;
    const uint32_t uids[] = {cred->uid, cred->euid, cred->suid, cred->fsuid};
    const uint32_t gids[] = {cred->gid, cred->egid, cred->sgid, cred->fsgid};
    uint32_t *uid_out[] = {&info->ruid, &info->euid, &info->suid, &info->fsuid};
    uint32_t *gid_out[] = {&info->rgid, &info->egid, &info->sgid, &info->fsgid};
    for (int i = 0; i < 4; ++i) {
        *uid_out[i] = kernel_cred_guest_id(caller, KERNEL_UID_MAP, uids[i]);
        *gid_out[i] = kernel_cred_guest_id(caller, KERNEL_GID_MAP, gids[i]);
    }
    info->mask = LINUX_PIDFD_INFO_PID | LINUX_PIDFD_INFO_CREDS;
    return 0;
}

// `argument` is NULL when the caller gave none (core/fd/sys_file.c).
static int64_t pidfd_ioctl(void *object, uint32_t request, void *argument) {
    if (request != KERNEL_PIDFD_GET_INFO) return -LINUX_ENOTTY;
    return argument ? pidfd_info(object, argument) : -LINUX_EINVAL;
}

// Its pid, identity and flags (KOPEN_NONBLOCK, KERNEL_PIDFD_THREAD, KERNEL_PIDFD_CLONING: a fork
// handoff's copy).
static void put_record(const PidFile *file, SnapshotWriter *out) {
    snapshot_put_u32(out, (uint32_t)file->pid);
    snapshot_put_u64(out, file->identity);
    snapshot_put_u32(out, (file->flags & (KOPEN_NONBLOCK | KERNEL_PIDFD_THREAD)) | (file->cloning ? KERNEL_PIDFD_CLONING : 0));
}

static int get_record(Instance *instance, SnapshotReader *in, GuestFdResource *out) {
    int32_t pid = (int32_t)snapshot_get_u32(in);
    uint64_t identity = snapshot_get_u64(in);
    unsigned flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    if (pid <= 0 || (flags & ~(unsigned)(KOPEN_NONBLOCK | KERNEL_PIDFD_THREAD | KERNEL_PIDFD_CLONING)))
        return -LINUX_EINVAL;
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
    .fdinfo = pidfd_fdinfo, .ioctl = pidfd_ioctl,
    .snapshot = pidfd_snapshot, .close = pidfd_close,
};

int kernel_pidfd_create(Instance *instance, int32_t pid, uint64_t identity, unsigned flags, GuestFdResource *out) {
    PidFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    int thread = !!(flags & KERNEL_PIDFD_THREAD);
    *file = (PidFile){.instance = instance, .pid = pid, .identity = identity, .flags = open_flags(thread, flags),
                      .thread = (uint8_t)thread, .cloning = !!(flags & KERNEL_PIDFD_CLONING)};
    if (instance && instance->wake && instance->task_exits)
        kernel_wake_watch(instance->wake, &file->watch, instance->task_exits);
    // Its process's status outlives its reaping (PIDFD_INFO_EXIT).
    if (instance && instance->processes && !thread) kernel_ptable_pidfd_made(instance->processes, pid, identity);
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
    if (flags & ~(uint64_t)(KERNEL_PIDFD_NONBLOCK | KERNEL_PIDFD_THREAD)) return -LINUX_EINVAL;
    if ((int32_t)pid != pid || pid <= 0) return -LINUX_EINVAL;
    int32_t canonical = kernel_ptable_pid_resolve(table, process->pid, (int32_t)pid);
    KernelPidRecord record;
    if (!canonical || kernel_ptable_get(table, canonical, &record)) return -LINUX_ESRCH;
    // A thread other than its group's first names no process (Linux 6.9 and later: ENOENT).
    if (record.kind != KERNEL_PID_PROCESS && !(flags & KERNEL_PIDFD_THREAD)) return -LINUX_ENOENT;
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

// The process or thread `resource` names, canonical: a pidfd's, or an open /proc/ID directory's,
// whose allocation it was opened on; and whether a signal goes to that thread unless the caller
// says otherwise (a pidfd of PIDFD_THREAD's). 0 or a negative errno.
static int named_task(KernelProcessTable *table, const GuestFdResource *resource, int32_t *pid, int *thread) {
    KernelPidRecord record;
    if (kernel_pidfd_is_resource(resource)) {
        const PidFile *file = resource->metadata;
        if (state_of(file, &record) == PID_GONE) return -LINUX_ESRCH;
        *pid = file->pid;
        *thread = file->thread;
        return 0;
    }
    uint64_t identity;
    int32_t opened = kernel_procfs_process_directory(resource, &identity);
    if (!opened) return -LINUX_EBADF;
    if (kernel_ptable_get(table, opened, &record) || record.identity != identity) return -LINUX_ESRCH;
    *pid = opened;
    *thread = 0;
    return 0;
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
    int thread;
    error = named_task(table, guest_file_resource(description), &canonical, &thread);
    guest_file_release(description);
    if (error) return error;
    // A process outside the caller's pid namespace (Linux's access_pidfd_pidns).
    if (!kernel_ptable_pid_visible(table, process->pid, canonical)) return -LINUX_EINVAL;
    KernelSignalScope scope = flags == PIDFD_SIGNAL_THREAD           ? KERNEL_SIGNAL_TO_THREAD
                              : flags == PIDFD_SIGNAL_PROCESS_GROUP ? KERNEL_SIGNAL_TO_GROUP
                              : flags == PIDFD_SIGNAL_THREAD_GROUP  ? KERNEL_SIGNAL_TO_PROCESS
                              : thread                               ? KERNEL_SIGNAL_TO_THREAD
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

int kernel_pidfd_cloning(const GuestFdResource *resource) {
    return resource && resource->ops == &pidfd_ops && ((const PidFile *)resource->metadata)->cloning;
}
