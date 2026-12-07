#include "core/task/signalfd.h"
#include "core/task/timer.h"
#include "core/errno_map.h"
#include "core/fd/fd_events.h"
#include "core/fd/shared_status.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/types.h"
#include "core/event/waiter.h"

#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

enum { SIGKILL_ = 9, SIGSTOP_ = 19 };

// The file's description is its mask and its status flags (core/fd/shared_status.h: the identity is
// the mask), which SCM_RIGHTS and exec share; what it reads is the signals of the process that has
// this file, as Linux's reads the reader's.
typedef struct KernelSignalfd {
    KernelProcess *process;
    KernelSharedStatus status;
    KernelWaiterQueue wq;
#ifndef _WIN32
    int notify_pipe[2]; // readable while signals in the mask are pending
    int pipe_signaled;
#endif
    struct KernelSignalfd *next;
} KernelSignalfd;

static const KernelFileOps signalfd_ops;

static void lock_list(KernelProcess *process) {
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak(&process->signalfds_lock, &idle, 1)) idle = 0;
}

static void unlock_list(KernelProcess *process) { atomic_store(&process->signalfds_lock, 0); }

static uint64_t mask_of(const KernelSignalfd *signalfd) { return kernel_shared_status_identity(&signalfd->status); }

// What the signalfd can take now: the process's pending signals, and the calling thread's.
static uint64_t pending(const KernelSignalfd *signalfd) {
    uint64_t signals = kernel_signal_queue_pending(&signalfd->process->shared_pending);
    if (kernel_current && kernel_current->process == signalfd->process)
        signals |= kernel_signal_queue_pending(&kernel_current->pending);
    return signals & mask_of(signalfd);
}

// Brings the notification pipe in line with what is pending, and wakes the waiters.
static void sync_locked(KernelSignalfd *signalfd) {
    int ready = pending(signalfd) != 0;
#ifndef _WIN32
    if (ready && !signalfd->pipe_signaled && signalfd->notify_pipe[1] >= 0) {
        unsigned char byte = 1;
        if (write(signalfd->notify_pipe[1], &byte, 1) == 1) signalfd->pipe_signaled = 1;
    } else if (!ready && signalfd->pipe_signaled && signalfd->notify_pipe[0] >= 0) {
        unsigned char buffer[16];
        while (read(signalfd->notify_pipe[0], buffer, sizeof(buffer)) > 0) {}
        signalfd->pipe_signaled = 0;
    }
#endif
    if (ready) kernel_wq_notify(&signalfd->wq, GUEST_EVENT_IN);
}

void kernel_signalfd_wake(KernelProcess *process) {
    if (!process->signalfds) return;
    lock_list(process);
    for (KernelSignalfd *signalfd = process->signalfds; signalfd; signalfd = signalfd->next) sync_locked(signalfd);
    unlock_list(process);
}

// ---- KernelFileOps ------------------------------------------------------------------------------

static int64_t signalfd_read(void *object, void *buffer, size_t size, unsigned open_flags) {
    (void)open_flags;
    KernelSignalfd *signalfd = object;
    if (size < sizeof(LinuxSignalfdSiginfo)) return -LINUX_EINVAL;
    KernelTask *reader = kernel_current && kernel_current->process == signalfd->process ? kernel_current : NULL;
    size_t count = 0, most = size / sizeof(LinuxSignalfdSiginfo);
    uint64_t mask = mask_of(signalfd);
    LinuxSignalfdSiginfo info;
    while (count < most && ((reader && kernel_signal_queue_take(&reader->pending, mask, &info)) ||
                            kernel_signal_queue_take(&signalfd->process->shared_pending, mask, &info))) {
        kernel_timer_taken(signalfd->process, &info); // a POSIX timer's: what its timer missed
        // signalfd projects the siginfo union by signal number and code, even
        // when a custom child exit signal carries a child payload.
        if (info.child_event) {
            LinuxSigInfo raw;
            kernel_siginfo_encode(&info, &raw);
            kernel_siginfo_decode(&raw, &info, 0);
        }
        memcpy((unsigned char *)buffer + count++ * sizeof(info), &info, sizeof(info));
    }
    if (count) kernel_signalfd_wake(signalfd->process);
    return count ? (int64_t)(count * sizeof(info)) : -LINUX_EAGAIN;
}

static int64_t signalfd_write(void *object, const void *buffer, size_t size, unsigned open_flags) {
    (void)object, (void)buffer, (void)size, (void)open_flags;
    return -LINUX_EINVAL;
}

static uint32_t signalfd_poll_mask(void *object) {
    return pending(object) ? GUEST_EVENT_IN : 0;
}

static KernelWaiterQueue *signalfd_wait_queue(void *object, int for_write) {
    return for_write ? NULL : &((KernelSignalfd *)object)->wq;
}

static int signalfd_get_flags(void *object) {
    return (int)kernel_shared_status_flags(&((KernelSignalfd *)object)->status);
}

static int signalfd_set_flags(void *object, unsigned open_flags) {
    kernel_shared_status_set_flags(&((KernelSignalfd *)object)->status, KOPEN_NONBLOCK, open_flags);
    return 0;
}

static int signalfd_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    KernelSignalfd *signalfd = object;
    *identity = 0; // the description's: the mask
    return kernel_shared_status_share(&signalfd->status, signalfd->process->instance, create, id);
}

static void signalfd_description_created(void *object, GuestFileDescription *file) {
    kernel_shared_status_created(&((KernelSignalfd *)object)->status, file);
}

static int signalfd_fork_prepare(void *object, int32_t child, int undo) {
    KernelSignalfd *signalfd = object;
    return kernel_shared_status_fork_prepare(&signalfd->status, signalfd->process->instance, child, undo);
}

static int signalfd_stat(void *object, KernelStat *out) {
    (void)object;
    memset(out, 0, sizeof(*out));
    out->mode = 0600u;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static void signalfd_free(KernelSignalfd *signalfd) {
    kernel_shared_status_close(&signalfd->status);
    kernel_wq_destroy(&signalfd->wq);
#ifndef _WIN32
    if (signalfd->notify_pipe[0] >= 0) close(signalfd->notify_pipe[0]);
    if (signalfd->notify_pipe[1] >= 0) close(signalfd->notify_pipe[1]);
#endif
    free(signalfd);
}

static void signalfd_close(GuestFdResource resource) {
    KernelSignalfd *signalfd = resource.metadata;
    if (!signalfd) return;
    KernelProcess *process = signalfd->process;
    lock_list(process);
    KernelSignalfd **link = &process->signalfds;
    while (*link && *link != signalfd) link = &(*link)->next;
    if (*link == signalfd) *link = signalfd->next;
    unlock_list(process);
    kernel_wq_notify(&signalfd->wq, GUEST_EVENT_HUP);
    signalfd_free(signalfd);
}

static int signalfd_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("signalfd", out, cap);
}

// Snapshot: the mask and whether reads block. The signals it would read are the process's and the
// threads' pending ones, which the snapshot records with them.
static void put_settings(const KernelSignalfd *signalfd, SnapshotWriter *out) {
    snapshot_put_u64(out, mask_of(signalfd));
    snapshot_put_u8(out, (kernel_shared_status_flags(&signalfd->status) & KOPEN_NONBLOCK) != 0);
}

static int signalfd_snapshot(void *object, SnapshotWriter *out) {
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_SIGNALFD);
    put_settings(object, out);
    return 0;
}

static const KernelFileOps signalfd_ops = {
    .scope = KSCOPE_PROCESS,
    .snapshot = signalfd_snapshot,
    .read = signalfd_read,
    .write = signalfd_write,
    .poll_mask = signalfd_poll_mask,
    .wait_queue = signalfd_wait_queue,
    .get_flags = signalfd_get_flags,
    .set_flags = signalfd_set_flags,
    .stat = signalfd_stat,
    .describe = signalfd_describe,
    .description_created = signalfd_description_created,
    .fork_prepare = signalfd_fork_prepare,
    .share = signalfd_share,
    .remade_by = KERNEL_REMADE_BY_SIGNALFD,
};

int kernel_signalfd_is_resource(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_KERNEL && resource.ops == &signalfd_ops;
}

#ifndef _WIN32
int kernel_signalfd_notify_fd(GuestFdResource resource) {
    return kernel_signalfd_is_resource(resource) ? ((KernelSignalfd *)resource.metadata)->notify_pipe[0] : -1;
}
#endif

static KernelSignalfd *signalfd_new(KernelProcess *process, uint64_t mask, unsigned flags) {
    KernelSignalfd *signalfd = calloc(1, sizeof(*signalfd));
    if (!signalfd) return NULL;
    signalfd->process = process;
    kernel_shared_status_init(&signalfd->status, KOPEN_RDWR | (flags & KOPEN_NONBLOCK), mask);
    kernel_wq_init(&signalfd->wq);
#ifndef _WIN32
    signalfd->notify_pipe[0] = signalfd->notify_pipe[1] = -1;
    if (pipe(signalfd->notify_pipe) == 0) {
        for (int end = 0; end < 2; ++end) {
            fcntl(signalfd->notify_pipe[end], F_SETFD, FD_CLOEXEC);
            int status = fcntl(signalfd->notify_pipe[end], F_GETFL);
            if (status >= 0) fcntl(signalfd->notify_pipe[end], F_SETFL, status | O_NONBLOCK);
        }
    }
#endif
    return signalfd;
}

// Puts a new signalfd on its process's list, which signals wake.
static void enlist(KernelSignalfd *signalfd) {
    KernelProcess *process = signalfd->process;
    lock_list(process);
    signalfd->next = process->signalfds;
    process->signalfds = signalfd;
    sync_locked(signalfd);
    unlock_list(process);
}

int64_t kernel_signalfd(GuestFdTable *files, KernelProcess *process, int old_fd, uint64_t mask, unsigned flags) {
    if (flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    mask &= ~((UINT64_C(1) << (SIGKILL_ - 1)) | (UINT64_C(1) << (SIGSTOP_ - 1)));
    if (old_fd != -1) {
        const GuestFdResource *existing = guest_fd_get(files, old_fd);
        if (!existing) return -LINUX_EBADF;
        if (!kernel_signalfd_is_resource(*existing)) return -LINUX_EINVAL;
        KernelSignalfd *signalfd = existing->metadata;
        lock_list(process);
        kernel_shared_status_set_identity(&signalfd->status, mask);
        sync_locked(signalfd);
        unlock_list(process);
        return old_fd; // signalfd4 on an existing one changes only its mask
    }

    KernelSignalfd *signalfd = signalfd_new(process, mask, flags);
    if (!signalfd) return -LINUX_ENOMEM;
    GuestFdResource resource = {.metadata = signalfd, .ops = &signalfd_ops, .close = signalfd_close,
                                .kind = GUEST_FILE_KERNEL};
    int fd = guest_fd_add(files, resource, (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    if (fd < 0) {
        signalfd_free(signalfd);
        return fd;
    }
    enlist(signalfd);
    return fd;
}

int kernel_signalfd_handoff_put(const GuestFdResource *resource, SnapshotWriter *out) {
    if (!kernel_signalfd_is_resource(*resource)) return 0;
    put_settings(resource->metadata, out);
    return 1;
}

int kernel_signalfd_handoff_get(KernelProcess *process, SnapshotReader *in, GuestFdResource *out) {
    uint64_t mask = snapshot_get_u64(in);
    unsigned flags = snapshot_get_u8(in) ? KOPEN_NONBLOCK : 0;
    if (in->error) return in->error;
    KernelSignalfd *signalfd = signalfd_new(process, mask, flags);
    if (!signalfd) return -LINUX_ENOMEM;
    *out = (GuestFdResource){.metadata = signalfd, .ops = &signalfd_ops, .close = signalfd_close,
                             .kind = GUEST_FILE_KERNEL};
    enlist(signalfd);
    return 0;
}

int kernel_signalfd_adopt(KernelProcess *process, KernelObjectId id, GuestFdResource *out) {
    KernelSignalfd *signalfd = signalfd_new(process, 0, 0);
    if (!signalfd) return -LINUX_ENOMEM;
    int error = kernel_shared_status_adopt(&signalfd->status, process->instance, id);
    if (error) {
        signalfd_free(signalfd);
        return error;
    }
    *out = (GuestFdResource){.metadata = signalfd, .ops = &signalfd_ops, .close = signalfd_close,
                             .kind = GUEST_FILE_KERNEL};
    enlist(signalfd);
    return 0;
}

static int signalfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version;
    return kernel_signalfd_handoff_get(restore->process, in, out);
}

const KernelSnapshotFileKind kernel_signalfd_snapshot_kind = {KERNEL_SNAPSHOT_FILE_SIGNALFD, 0, signalfd_restore, NULL};
