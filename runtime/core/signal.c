#include "signal.h"
#include "errno_map.h"
#include "fd_events.h"
#include "types.h"

#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

// ---- SROP Cookie Stack ----

uint64_t kernel_srop_push(KernelSropCookieStack *stack, uint64_t frame_addr, uint64_t random_cookie) {
    if (!random_cookie) random_cookie = UINT64_C(0x9e3779b97f4a7c15);
    if (stack->depth >= KERNEL_SROP_MAX_DEPTH) {
        // Shift down oldest entry so deeply nested signals still track latest frames.
        memmove(stack->frames, stack->frames + 1, (KERNEL_SROP_MAX_DEPTH - 1) * sizeof(uint64_t));
        memmove(stack->cookies, stack->cookies + 1, (KERNEL_SROP_MAX_DEPTH - 1) * sizeof(uint64_t));
        stack->depth = KERNEL_SROP_MAX_DEPTH - 1;
    }
    stack->frames[stack->depth] = frame_addr;
    stack->cookies[stack->depth] = random_cookie;
    ++stack->depth;
    return random_cookie;
}

int kernel_srop_verify_and_pop(KernelSropCookieStack *stack, uint64_t frame_addr, uint64_t cookie) {
    if (!stack->depth || !cookie) return -1;
    unsigned top = stack->depth - 1;
    if (stack->frames[top] != frame_addr || stack->cookies[top] != cookie) return -1;
    stack->frames[top] = 0;
    stack->cookies[top] = 0;
    stack->depth = top;
    return 0;
}

void kernel_srop_reset(KernelSropCookieStack *stack) {
    memset(stack, 0, sizeof(*stack));
}

// ---- siginfo_t ----

void kernel_siginfo_encode(const LinuxSignalfdSiginfo *in, LinuxSigInfo *out) {
    enum { SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGFPE_ = 8, SIGSEGV_ = 11, SIGCHLD_ = 17 };
    enum { SI_QUEUE_ = -1, SI_TIMER_ = -2, SI_MESGQ_ = -3 };
    memset(out, 0, sizeof(*out));
    out->signo = (int32_t)in->ssi_signo;
    out->error = in->ssi_errno;
    out->code = in->ssi_code;
    int signo = (int)in->ssi_signo, by_kernel = in->ssi_code > 0;
    if (by_kernel && signo == SIGCHLD_) {
        out->child.pid = (int32_t)in->ssi_pid;
        out->child.uid = in->ssi_uid;
        out->child.status = in->ssi_status;
        out->child.utime = (int64_t)in->ssi_utime;
        out->child.stime = (int64_t)in->ssi_stime;
    } else if (by_kernel && (signo == SIGSEGV_ || signo == SIGBUS_ || signo == SIGILL_ || signo == SIGFPE_ ||
                             signo == SIGTRAP_)) {
        out->fault.address = in->ssi_addr;
    } else if (in->ssi_code == SI_TIMER_) {
        out->timer.timer = (int32_t)in->ssi_tid;
        out->timer.overrun = (int32_t)in->ssi_overrun;
        out->timer.value = in->ssi_ptr;
    } else if (in->ssi_code == SI_QUEUE_ || in->ssi_code == SI_MESGQ_) {
        out->queue.pid = (int32_t)in->ssi_pid;
        out->queue.uid = in->ssi_uid;
        out->queue.value = in->ssi_ptr;
    } else {
        out->kill.pid = (int32_t)in->ssi_pid;
        out->kill.uid = in->ssi_uid;
    }
}

// ---- KernelSignalQueue ----

int kernel_signal_queue_post(KernelSignalQueue *queue, const LinuxSignalfdSiginfo *info) {
    uint64_t bit = UINT64_C(1) << (info->ssi_signo - 1);
    // Whoever claims the slot owns its info until the signal is pending.
    if (atomic_fetch_or_explicit(&queue->claimed, bit, memory_order_acquire) & bit) return 0;
    queue->info[info->ssi_signo - 1] = *info;
    atomic_fetch_or_explicit(&queue->set, bit, memory_order_release);
    return 1;
}

int kernel_signal_queue_take(KernelSignalQueue *queue, uint64_t wanted, LinuxSignalfdSiginfo *out) {
    for (;;) {
        uint64_t ready = kernel_signal_queue_pending(queue) & wanted;
        if (!ready) return 0;
        unsigned index = (unsigned)__builtin_ctzll(ready);
        uint64_t bit = UINT64_C(1) << index;
        LinuxSignalfdSiginfo info = queue->info[index];
        // Another thread may have taken it meanwhile; then its info may be a newer post's.
        if (!(atomic_fetch_and_explicit(&queue->set, ~bit, memory_order_acq_rel) & bit)) continue;
        atomic_fetch_and_explicit(&queue->claimed, ~bit, memory_order_release);
        if (out) *out = info;
        return (int)index + 1;
    }
}

void kernel_signal_queue_clear(KernelSignalQueue *queue) {
    atomic_store_explicit(&queue->set, 0, memory_order_relaxed);
    atomic_store_explicit(&queue->claimed, 0, memory_order_relaxed);
}

// ---- Platform Lock Helpers ----

static inline void sig_lock(KernelSignalState *s) {
    kernel_mutex_lock(&s->lock);
}

static inline void sig_unlock(KernelSignalState *s) {
    kernel_mutex_unlock(&s->lock);
}

// ---- KernelSignalfd ----

struct KernelSignalfd {
    KernelSignalState *state;
    uint64_t mask;
    int nonblock;
    KernelWaiterQueue wq;
#ifndef _WIN32
    int notify_pipe[2];
    int pipe_signaled;
#endif
    struct KernelSignalfd *next;
};

static const KernelFileOps g_signalfd_ops;

static void signalfd_sync_locked(KernelSignalfd *sfd, uint64_t pending_mask) {
    int ready = (pending_mask & sfd->mask) != 0;
#ifndef _WIN32
    if (ready && !sfd->pipe_signaled && sfd->notify_pipe[1] >= 0) {
        unsigned char b = 1;
        if (write(sfd->notify_pipe[1], &b, 1) == 1) sfd->pipe_signaled = 1;
    } else if (!ready && sfd->pipe_signaled && sfd->notify_pipe[0] >= 0) {
        unsigned char buf[16];
        while (read(sfd->notify_pipe[0], buf, sizeof(buf)) > 0) {}
        sfd->pipe_signaled = 0;
    }
#endif
    if (ready) kernel_wq_notify(&sfd->wq, GUEST_EVENT_IN);
}

static void sync_all_signalfds_locked(KernelSignalState *state) {
    uint64_t pending = kernel_signal_pending_hint(state);
    for (KernelSignalfd *s = state->signalfds; s; s = s->next) signalfd_sync_locked(s, pending);
}

void kernel_signal_state_init(KernelSignalState *state) {
    memset(state, 0, sizeof(*state));
    kernel_signal_queue_clear(&state->pending);
    kernel_mutex_init(&state->lock);
    kernel_cond_init(&state->changed);
}

void kernel_signal_state_destroy(KernelSignalState *state) {
    kernel_cond_destroy(&state->changed);
    kernel_mutex_destroy(&state->lock);
}

void kernel_signal_state_reset_after_fork(KernelSignalState *state) {
    kernel_mutex_init(&state->lock);
    kernel_cond_init(&state->changed);
    kernel_signal_queue_clear(&state->pending);
    sync_all_signalfds_locked(state);
}

int kernel_signal_queue(KernelSignalState *state, int signo, uint32_t pid, uint32_t uid, int32_t code) {
    if (signo < 0 || signo > 64) return -LINUX_EINVAL;
    if (signo == 0) return 0;
    LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signo, .ssi_code = code, .ssi_pid = pid, .ssi_uid = uid};
    sig_lock(state);
    kernel_signal_queue_post(&state->pending, &info);
    sync_all_signalfds_locked(state);
    kernel_cond_broadcast(&state->changed);
    sig_unlock(state);
    return 0;
}

// Takes from the queue under the lock, so that the signalfds see the change with it.
static int dequeue(KernelSignalState *state, uint64_t wanted, LinuxSignalfdSiginfo *out) {
    if (!(kernel_signal_pending_hint(state) & wanted)) return 0;
    sig_lock(state);
    int signal = kernel_signal_queue_take(&state->pending, wanted, out);
    if (signal) sync_all_signalfds_locked(state);
    sig_unlock(state);
    return signal;
}

int kernel_signal_dequeue_masked(KernelSignalState *state, uint64_t blocked_mask, LinuxSignalfdSiginfo *out) {
    return dequeue(state, ~blocked_mask, out);
}

int kernel_signal_dequeue_set(KernelSignalState *state, uint64_t wanted_mask, LinuxSignalfdSiginfo *out) {
    return dequeue(state, wanted_mask, out);
}

void kernel_signal_notify_waiters(KernelSignalState *state) {
    sig_lock(state);
    kernel_cond_broadcast(&state->changed);
    sig_unlock(state);
}

void kernel_signal_clear_all(KernelSignalState *state) {
    sig_lock(state);
    kernel_signal_queue_clear(&state->pending);
    sync_all_signalfds_locked(state);
    sig_unlock(state);
}

// ---- KernelFileOps for KernelSignalfd ----

static int64_t signalfd_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    KernelSignalfd *sfd = (KernelSignalfd *)obj;
    if (len < sizeof(LinuxSignalfdSiginfo)) return -LINUX_EINVAL;
    size_t max_items = len / sizeof(LinuxSignalfdSiginfo);
    unsigned char *dst = (unsigned char *)buf;
    size_t got = 0;

    sig_lock(sfd->state);
    LinuxSignalfdSiginfo info;
    while (got < max_items && kernel_signal_queue_take(&sfd->state->pending, sfd->mask, &info))
        memcpy(dst + got++ * sizeof(LinuxSignalfdSiginfo), &info, sizeof(info));
    if (got) sync_all_signalfds_locked(sfd->state);
    sig_unlock(sfd->state);

    if (!got) return -LINUX_EAGAIN;
    return (int64_t)(got * sizeof(LinuxSignalfdSiginfo));
}

static int64_t signalfd_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)obj; (void)buf; (void)len; (void)open_flags;
    return -LINUX_EINVAL;
}

static uint32_t signalfd_poll_mask(void *obj) {
    KernelSignalfd *sfd = (KernelSignalfd *)obj;
    uint64_t hint = kernel_signal_pending_hint(sfd->state);
    return (hint & sfd->mask) ? GUEST_EVENT_IN : 0;
}

static KernelWaiterQueue *signalfd_wait_queue(void *obj, int for_write) {
    return for_write ? NULL : &((KernelSignalfd *)obj)->wq;
}

static int signalfd_get_flags(void *obj) {
    KernelSignalfd *sfd = (KernelSignalfd *)obj;
    return KOPEN_RDWR | (sfd->nonblock ? KOPEN_NONBLOCK : 0);
}

static int signalfd_set_flags(void *obj, unsigned open_flags) {
    KernelSignalfd *sfd = (KernelSignalfd *)obj;
    sfd->nonblock = (open_flags & KOPEN_NONBLOCK) != 0;
    return 0;
}

static int signalfd_stat(void *obj, KernelStat *out) {
    (void)obj;
    memset(out, 0, sizeof(*out));
    out->mode = 0600u;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static void signalfd_close(GuestFdResource res) {
    KernelSignalfd *sfd = (KernelSignalfd *)res.metadata;
    if (!sfd) return;
    sig_lock(sfd->state);
    KernelSignalfd **link = &sfd->state->signalfds;
    while (*link && *link != sfd) link = &(*link)->next;
    if (*link == sfd) *link = sfd->next;
    sig_unlock(sfd->state);
    kernel_wq_notify(&sfd->wq, GUEST_EVENT_HUP);
    kernel_wq_destroy(&sfd->wq);
#ifndef _WIN32
    if (sfd->notify_pipe[0] >= 0) close(sfd->notify_pipe[0]);
    if (sfd->notify_pipe[1] >= 0) close(sfd->notify_pipe[1]);
#endif
    free(sfd);
}

static const KernelFileOps g_signalfd_ops = {
    .read       = signalfd_read,
    .write      = signalfd_write,
    .poll_mask  = signalfd_poll_mask,
    .wait_queue = signalfd_wait_queue,
    .get_flags  = signalfd_get_flags,
    .set_flags  = signalfd_set_flags,
    .stat       = signalfd_stat,
};

int kernel_signalfd_is_resource(GuestFdResource res) {
    return res.kind == GUEST_FILE_KERNEL && res.ops == &g_signalfd_ops;
}

#ifndef _WIN32
int kernel_signalfd_notify_fd(GuestFdResource res) {
    if (!kernel_signalfd_is_resource(res)) return -1;
    return ((KernelSignalfd *)res.metadata)->notify_pipe[0];
}
#endif

int64_t kernel_signalfd_op(GuestFdTable *files, KernelSignalState *state,
                           int old_fd, uint64_t mask, unsigned flags) {
    if (flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    // SIGKILL (9) and SIGSTOP (19) cannot be caught via signalfd.
    mask &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));

    if (old_fd != -1) {
        const GuestFdResource *existing = guest_fd_get(files, old_fd);
        if (!existing) return -LINUX_EBADF;
        if (!kernel_signalfd_is_resource(*existing)) return -LINUX_EINVAL;
        KernelSignalfd *sfd = (KernelSignalfd *)existing->metadata;
        sig_lock(state);
        sfd->mask = mask;
        if (flags & KOPEN_NONBLOCK) sfd->nonblock = 1;
        signalfd_sync_locked(sfd, kernel_signal_pending_hint(state));
        sig_unlock(state);
        if (flags & KOPEN_CLOEXEC) guest_fd_set_flags(files, old_fd, GUEST_FD_CLOEXEC);
        return old_fd;
    }

    KernelSignalfd *sfd = calloc(1, sizeof(*sfd));
    if (!sfd) return -LINUX_ENOMEM;
    sfd->state = state;
    sfd->mask = mask;
    sfd->nonblock = (flags & KOPEN_NONBLOCK) != 0;
    kernel_wq_init(&sfd->wq);
#ifndef _WIN32
    sfd->notify_pipe[0] = sfd->notify_pipe[1] = -1;
    if (pipe(sfd->notify_pipe) == 0) {
        for (int i = 0; i < 2; ++i) {
            fcntl(sfd->notify_pipe[i], F_SETFD, FD_CLOEXEC);
            int fl = fcntl(sfd->notify_pipe[i], F_GETFL);
            if (fl >= 0) fcntl(sfd->notify_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
#endif

    GuestFdResource res = {
        .handle = 0,
        .metadata = sfd,
        .ops = &g_signalfd_ops,
        .close = signalfd_close,
        .kind = GUEST_FILE_KERNEL,
    };
    int fd = guest_fd_add(files, res, (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    if (fd < 0) {
        kernel_wq_destroy(&sfd->wq);
#ifndef _WIN32
        if (sfd->notify_pipe[0] >= 0) close(sfd->notify_pipe[0]);
        if (sfd->notify_pipe[1] >= 0) close(sfd->notify_pipe[1]);
#endif
        free(sfd);
        return fd;
    }

    sig_lock(state);
    sfd->next = state->signalfds;
    state->signalfds = sfd;
    signalfd_sync_locked(sfd, kernel_signal_pending_hint(state));
    sig_unlock(state);
    return fd;
}
