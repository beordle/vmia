#include "core/task/signalfd.h"
#include "core/task/timer.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/fd/shared_status.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/types.h"
#include "core/event/waiter.h"

#include <stdlib.h>
#include <string.h>

enum { SIGKILL_ = 9, SIGSTOP_ = 19 };

// The file's description is its mask and its status flags (core/fd/shared_status.h: the identity is
// the mask), which SCM_RIGHTS and exec share; what it reads is the signals of the process that
// reads it, as Linux's reads current's. Several processes may have the same file: a fork child's
// is its parent's, and one SCM_RIGHTS passed is the sender's, where they are in one host process
// (refactor/22-single-process.md, section 15). A host fork's child has a copy of the file, whose
// processes are the copies in its own memory.
//
// A process the file may read for, its creator and each process that read or polled it since, is
// on the file's list of watches and the file on the process's (KernelProcess.signalfds), so that
// a signal posted to the process wakes the file's waiters (kernel_signalfd_wake). A watch goes as
// the file closes or as its process ends (kernel_signalfd_process_end), whichever comes first. One
// spin lock of the host process guards every list: a watch is on two.
typedef struct KernelSignalfdWatch {
    KernelProcess *process;
    struct KernelSignalfd *signalfd;
    struct KernelSignalfdWatch *next_of_process, *next_of_file;
} KernelSignalfdWatch;

typedef struct KernelSignalfd {
    struct Instance *instance;
    KernelSharedStatus status;
    KernelWaiterQueue wq;
    KernelSignalfdWatch *watches;
} KernelSignalfd;

static const KernelFileOps signalfd_ops;

static _Atomic uint32_t watches_lock;

static void lock_watches(void) {
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&watches_lock, &idle, 1, memory_order_acquire, memory_order_relaxed))
        idle = 0;
}

static void unlock_watches(void) { atomic_store_explicit(&watches_lock, 0, memory_order_release); }

void kernel_signalfd_forked(void) { atomic_store_explicit(&watches_lock, 0, memory_order_release); }

static uint64_t mask_of(const KernelSignalfd *signalfd) { return kernel_shared_status_identity(&signalfd->status); }

// What `process` can take from the signalfd now: its pending signals, and the calling thread's
// when it is one of its threads.
static uint64_t pending_for(const KernelSignalfd *signalfd, const KernelProcess *process) {
    uint64_t signals = kernel_signal_queue_pending(&process->shared_pending);
    if (kernel_current && kernel_current->process == process)
        signals |= kernel_signal_queue_pending(&kernel_current->pending);
    return signals & mask_of(signalfd);
}

// Wakes the waiters when a signal in the mask is pending for `process`.
static void sync_locked(KernelSignalfd *signalfd, const KernelProcess *process) {
    if (pending_for(signalfd, process)) kernel_wq_notify(&signalfd->wq, GUEST_EVENT_IN);
}

void kernel_signalfd_wake(KernelProcess *process) {
    if (!process->signalfds) return;
    lock_watches();
    for (KernelSignalfdWatch *watch = process->signalfds; watch; watch = watch->next_of_process)
        sync_locked(watch->signalfd, process);
    unlock_watches();
}

// Puts `watch` (zeroed) on both lists, unless `process` has one already; with the lock held.
// Returns whether it is on them.
static int enlist_locked(KernelSignalfd *signalfd, KernelProcess *process, KernelSignalfdWatch *watch) {
    for (KernelSignalfdWatch *other = signalfd->watches; other; other = other->next_of_file)
        if (other->process == process) return 0;
    *watch = (KernelSignalfdWatch){.process = process, .signalfd = signalfd, .next_of_process = process->signalfds,
                                   .next_of_file = signalfd->watches};
    process->signalfds = watch;
    signalfd->watches = watch;
    return 1;
}

// `process` reads or polls the signalfd: a signal posted to it wakes the file's waiters from now on.
// Without memory for the watch it reads and polls all the same, and a wait is woken by others' signals.
static void watch(KernelSignalfd *signalfd, KernelProcess *process) {
    lock_watches();
    int found = 0;
    for (KernelSignalfdWatch *other = signalfd->watches; other && !found; other = other->next_of_file)
        found = other->process == process;
    unlock_watches();
    if (found) return;
    KernelSignalfdWatch *made = malloc(sizeof(*made));
    if (!made) return;
    lock_watches();
    int listed = enlist_locked(signalfd, process, made);
    if (listed) sync_locked(signalfd, process);
    unlock_watches();
    if (!listed) free(made);
}

static void unlink_locked(KernelSignalfdWatch *watch) {
    KernelSignalfdWatch **link = &watch->process->signalfds;
    while (*link && *link != watch) link = &(*link)->next_of_process;
    if (*link) *link = watch->next_of_process;
    link = &watch->signalfd->watches;
    while (*link && *link != watch) link = &(*link)->next_of_file;
    if (*link) *link = watch->next_of_file;
}

void kernel_signalfd_process_end(KernelProcess *process) {
    if (!process->signalfds) return;
    lock_watches();
    for (KernelSignalfdWatch *watch = process->signalfds, *next; watch; watch = next) {
        next = watch->next_of_process; // unlink_locked takes off `watch` alone
        unlink_locked(watch);
        free(watch);
    }
    unlock_watches();
}

void kernel_signalfd_process_moved(KernelProcess *to, KernelProcess *from) {
    lock_watches();
    while (from->signalfds) {
        KernelSignalfdWatch *watch = from->signalfds;
        from->signalfds = watch->next_of_process;
        // `to` may watch the same file already: one watch is enough.
        int twice = 0;
        for (KernelSignalfdWatch *other = watch->signalfd->watches; other && !twice; other = other->next_of_file)
            twice = other->process == to;
        if (twice) {
            KernelSignalfdWatch **link = &watch->signalfd->watches;
            while (*link && *link != watch) link = &(*link)->next_of_file;
            if (*link) *link = watch->next_of_file;
            free(watch);
            continue;
        }
        watch->process = to;
        watch->next_of_process = to->signalfds;
        to->signalfds = watch;
    }
    unlock_watches();
}

// The process the calling thread reads for: its own (a thread of the kernel's own, as a restore's
// or an epoll's evaluation without one, takes the first process the file watches for).
static KernelProcess *reader_process(KernelSignalfd *signalfd) {
    if (kernel_current) {
        watch(signalfd, kernel_current->process);
        return kernel_current->process;
    }
    lock_watches();
    KernelProcess *process = signalfd->watches ? signalfd->watches->process : NULL;
    unlock_watches();
    return process;
}

// ---- KernelFileOps ------------------------------------------------------------------------------

static int64_t signalfd_read(void *object, void *buffer, size_t size, unsigned open_flags) {
    (void)open_flags;
    KernelSignalfd *signalfd = object;
    if (size < sizeof(LinuxSignalfdSiginfo)) return -LINUX_EINVAL;
    KernelProcess *process = reader_process(signalfd);
    if (!process) return -LINUX_EAGAIN;
    KernelTask *reader = kernel_current && kernel_current->process == process ? kernel_current : NULL;
    size_t count = 0, most = size / sizeof(LinuxSignalfdSiginfo);
    uint64_t mask = mask_of(signalfd);
    LinuxSignalfdSiginfo info;
    while (count < most && ((reader && kernel_signal_queue_take(&reader->pending, mask, &info)) ||
                            kernel_signal_queue_take(&process->shared_pending, mask, &info))) {
        // A POSIX timer's: what its timer missed; one of a setting it no longer has is dropped.
        if (!kernel_timer_taken(process, &info)) continue;
        // signalfd projects the siginfo union by signal number and code, even
        // when a custom child exit signal carries a child payload.
        if (info.child_event) {
            LinuxSigInfo raw;
            kernel_siginfo_encode(&info, &raw);
            kernel_siginfo_decode(&raw, &info, 0);
        }
        memcpy((unsigned char *)buffer + count++ * sizeof(info), &info, sizeof(info));
    }
    if (count) kernel_signalfd_wake(process);
    return count ? (int64_t)(count * sizeof(info)) : -LINUX_EAGAIN;
}

static int64_t signalfd_write(void *object, const void *buffer, size_t size, unsigned open_flags) {
    (void)object, (void)buffer, (void)size, (void)open_flags;
    return -LINUX_EINVAL;
}

static uint32_t signalfd_poll_mask(void *object) {
    KernelProcess *process = reader_process(object);
    return process && pending_for(object, process) ? GUEST_EVENT_IN : 0;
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
    return kernel_shared_status_share(&signalfd->status, signalfd->instance, create, id);
}

static void signalfd_description_created(void *object, GuestFileDescription *file) {
    kernel_shared_status_created(&((KernelSignalfd *)object)->status, file);
}

static int signalfd_fork_prepare(void *object, int32_t child, int undo) {
    KernelSignalfd *signalfd = object;
    return kernel_shared_status_fork_prepare(&signalfd->status, signalfd->instance, child, undo);
}

// It takes the signals of the process that reads it, which is what Linux does: a host fork's child
// has a copy, whose watches name the processes of the child's memory. The parent's threads that
// waited on it are not in the child.
static int signalfd_after_fork(void *object, int in_child) {
    if (in_child) kernel_wq_forked(&((KernelSignalfd *)object)->wq);
    return 0;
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
    // One that was never enlisted has its first watch alone (signalfd_new).
    if (signalfd->watches && !signalfd->watches->signalfd) free(signalfd->watches);
    kernel_shared_status_close(&signalfd->status);
    kernel_wq_destroy(&signalfd->wq);
    free(signalfd);
}

static void signalfd_close(GuestFdResource resource) {
    KernelSignalfd *signalfd = resource.metadata;
    if (!signalfd) return;
    lock_watches();
    for (KernelSignalfdWatch *watch = signalfd->watches, *next; watch; watch = next) {
        next = watch->next_of_file; // unlink_locked takes off `watch` alone
        unlink_locked(watch);
        free(watch);
    }
    unlock_watches();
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
    .no_fasync = 1,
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
    .after_fork = signalfd_after_fork,
    .share = signalfd_share,
    .remade_by = KERNEL_REMADE_BY_SIGNALFD,
};

int kernel_signalfd_is_resource(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_KERNEL && resource.ops == &signalfd_ops;
}



// A new signalfd that watches `process` (its first watch made with it, so that a new file cannot
// lack memory for it later).
static KernelSignalfd *signalfd_new(KernelProcess *process, uint64_t mask, unsigned flags) {
    KernelSignalfd *signalfd = calloc(1, sizeof(*signalfd));
    KernelSignalfdWatch *first = malloc(sizeof(*first));
    if (!signalfd || !first) {
        free(signalfd);
        free(first);
        return NULL;
    }
    signalfd->instance = process->instance;
    signalfd->watches = first; // until enlist puts it on the process's list too
    *first = (KernelSignalfdWatch){.process = process};
    kernel_shared_status_init(&signalfd->status, KOPEN_RDWR | (flags & KOPEN_NONBLOCK), mask);
    kernel_wq_init(&signalfd->wq);
    return signalfd;
}

// Puts a new signalfd on its process's list, which signals wake.
static void enlist(KernelSignalfd *signalfd) {
    KernelSignalfdWatch *first = signalfd->watches;
    KernelProcess *process = first->process;
    signalfd->watches = NULL;
    lock_watches();
    enlist_locked(signalfd, process, first);
    sync_locked(signalfd, process);
    unlock_watches();
}

int64_t kernel_signalfd(GuestFdTable *files, KernelProcess *process, int old_fd, uint64_t mask, unsigned flags) {
    if (flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    mask &= ~((UINT64_C(1) << (SIGKILL_ - 1)) | (UINT64_C(1) << (SIGSTOP_ - 1)));
    if (old_fd != -1) {
        const GuestFdResource *existing = guest_fd_get(files, old_fd);
        if (!existing) return -LINUX_EBADF;
        if (!kernel_signalfd_is_resource(*existing)) return -LINUX_EINVAL;
        KernelSignalfd *signalfd = existing->metadata;
        watch(signalfd, process);
        lock_watches();
        kernel_shared_status_set_identity(&signalfd->status, mask);
        sync_locked(signalfd, process);
        unlock_watches();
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
