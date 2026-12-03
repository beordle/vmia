#include "pipe.h"
#include "errno_map.h"
#include "fd_events.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    KernelMutex lock; // Level 5
    KernelWaiterQueue waiters; // Level 7
    uint32_t head;
    uint32_t used;
    int readers;
    int writers;
    int dgram;
    struct KernelFifo *fifo; // the named pipe this is the pipe of, or NULL
    uint8_t buf[KERNEL_PIPE_CAP];
} PipeRing;

// An end of a pipe: is_write is 0 for the read end, 1 for the write end, and END_BOTH for a
// FIFO opened O_RDWR, which is both.
enum { END_BOTH = 2 };

typedef struct {
    PipeRing *ring;
    int is_write;
    unsigned open_flags;
} PipeEnd;

// A named pipe. Its lock comes before its ring's (both Level 5): a ring of a FIFO is released
// under the FIFO's lock, so an open never finds a ring that is going away.
struct KernelFifo {
    KernelMutex lock;
    PipeRing *ring; // while any end is open
    int refs;       // the file system's, and the ring's while there is one
    uint64_t reader_opens, writer_opens; // ends ever opened for reading, for writing
};

typedef struct {
    PipeRing *rx;
    PipeRing *tx;
    int dgram;
    int rd_closed;
    int wr_closed;
    unsigned open_flags;
} UnixPairEnd;

static PipeRing *ring_new(int dgram) {
    PipeRing *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    kernel_mutex_init(&r->lock);
    kernel_wq_init(&r->waiters);
    r->readers = 1;
    r->writers = 1;
    r->dgram = dgram;
    return r;
}

static void fifo_free(KernelFifo *fifo) {
    kernel_mutex_destroy(&fifo->lock);
    free(fifo);
}

static void ring_release(PipeRing *r, int is_write) {
    int destroy = 0;
    uint32_t wake_ev = 0;
    KernelFifo *fifo = r->fifo;
    if (fifo) kernel_mutex_lock(&fifo->lock);
    kernel_mutex_lock(&r->lock);
    if (is_write) {
        if (r->writers > 0 && --r->writers == 0)
            wake_ev = GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP;
    } else {
        if (r->readers > 0 && --r->readers == 0)
            wake_ev = GUEST_EVENT_OUT | GUEST_EVENT_ERR;
    }
    destroy = (r->readers == 0 && r->writers == 0);
    kernel_mutex_unlock(&r->lock);
    if (wake_ev) kernel_wq_notify(&r->waiters, wake_ev);
    int fifo_gone = 0;
    if (fifo && destroy) {
        // The next open of the FIFO starts an empty pipe, as Linux's does.
        fifo->ring = NULL;
        fifo_gone = --fifo->refs == 0;
    }
    if (fifo) kernel_mutex_unlock(&fifo->lock);
    if (destroy) {
        kernel_wq_destroy(&r->waiters);
        kernel_mutex_destroy(&r->lock);
        free(r);
    }
    if (fifo_gone) fifo_free(fifo);
}

static void ring_write_bytes(PipeRing *r, const void *src, size_t n) {
    size_t tail = (r->head + r->used) & (KERNEL_PIPE_CAP - 1);
    size_t first = KERNEL_PIPE_CAP - tail;
    if (first > n) first = n;
    memcpy(r->buf + tail, src, first);
    if (n > first) memcpy(r->buf, (const uint8_t *)src + first, n - first);
    r->used += (uint32_t)n;
}

static void ring_read_bytes(PipeRing *r, void *dst, size_t n) {
    size_t first = KERNEL_PIPE_CAP - r->head;
    if (first > n) first = n;
    if (dst) memcpy(dst, r->buf + r->head, first);
    if (n > first && dst) memcpy((uint8_t *)dst + first, r->buf, n - first);
    r->head = (r->head + (uint32_t)n) & (KERNEL_PIPE_CAP - 1);
    r->used -= (uint32_t)n;
}

static int64_t ring_try_read(PipeRing *r, void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    if (r->used == 0) {
        int eof = (r->writers == 0);
        kernel_mutex_unlock(&r->lock);
        return eof ? 0 : -LINUX_EAGAIN;
    }
    int64_t got = 0;
    if (r->dgram) {
        uint32_t dlen = 0;
        ring_read_bytes(r, &dlen, sizeof(dlen));
        size_t copy = dlen < len ? dlen : len;
        ring_read_bytes(r, buf, copy);
        if (dlen > copy) ring_read_bytes(r, NULL, dlen - copy);
        got = (int64_t)copy;
    } else {
        size_t take = r->used < len ? r->used : len;
        ring_read_bytes(r, buf, take);
        got = (int64_t)take;
    }
    kernel_mutex_unlock(&r->lock);
    kernel_wq_notify(&r->waiters, GUEST_EVENT_OUT);
    return got;
}

static int64_t ring_try_write(PipeRing *r, const void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    if (r->readers == 0) {
        kernel_mutex_unlock(&r->lock);
        return -LINUX_EPIPE;
    }
    size_t free_space = KERNEL_PIPE_CAP - r->used;
    if (r->dgram) {
        if (len > KERNEL_PIPE_CAP - sizeof(uint32_t)) {
            kernel_mutex_unlock(&r->lock);
            return -LINUX_EMSGSIZE;
        }
        size_t need = sizeof(uint32_t) + len;
        if (free_space < need) {
            kernel_mutex_unlock(&r->lock);
            return -LINUX_EAGAIN;
        }
        uint32_t dlen = (uint32_t)len;
        ring_write_bytes(r, &dlen, sizeof(dlen));
        if (len) ring_write_bytes(r, buf, len);
        kernel_mutex_unlock(&r->lock);
        kernel_wq_notify(&r->waiters, GUEST_EVENT_IN);
        return (int64_t)len;
    }
    if (len == 0) {
        kernel_mutex_unlock(&r->lock);
        return 0;
    }
    // POSIX PIPE_BUF atomicity: writes <= 4096 must fit completely.
    if (len <= KERNEL_PIPE_BUF) {
        if (free_space < len) {
            kernel_mutex_unlock(&r->lock);
            return -LINUX_EAGAIN;
        }
        ring_write_bytes(r, buf, len);
        kernel_mutex_unlock(&r->lock);
        kernel_wq_notify(&r->waiters, GUEST_EVENT_IN);
        return (int64_t)len;
    }
    if (free_space == 0) {
        kernel_mutex_unlock(&r->lock);
        return -LINUX_EAGAIN;
    }
    size_t put = free_space < len ? free_space : len;
    ring_write_bytes(r, buf, put);
    kernel_mutex_unlock(&r->lock);
    kernel_wq_notify(&r->waiters, GUEST_EVENT_IN);
    return (int64_t)put;
}

static uint32_t ring_poll_read(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    uint32_t mask = (r->used > 0 ? GUEST_EVENT_IN : 0) |
                    (r->writers == 0 ? (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP) : 0);
    kernel_mutex_unlock(&r->lock);
    return mask;
}

static uint32_t ring_poll_write(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    uint32_t mask = (r->readers == 0)
                        ? GUEST_EVENT_ERR
                        : ((KERNEL_PIPE_CAP - r->used > 0) ? GUEST_EVENT_OUT : 0);
    kernel_mutex_unlock(&r->lock);
    return mask;
}

// ---- PipeEnd KernelFileOps ----

static int64_t pipe_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    PipeEnd *end = obj;
    if (end->is_write == 1) return -LINUX_EBADF;
    if (len == 0) return 0;
    return ring_try_read(end->ring, buf, len);
}

static int64_t pipe_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    PipeEnd *end = obj;
    if (end->is_write == 0) return -LINUX_EBADF;
    return ring_try_write(end->ring, buf, len);
}

static int64_t pipe_ioctl(void *obj, uint32_t req, void *arg) {
    PipeEnd *end = obj;
    if (req == KERNEL_FIONREAD && arg) {
        kernel_mutex_lock(&end->ring->lock);
        int32_t avail = (int32_t)end->ring->used;
        kernel_mutex_unlock(&end->ring->lock);
        memcpy(arg, &avail, sizeof(avail));
        return 0;
    }
    return -LINUX_ENOTTY;
}

static uint32_t pipe_poll_mask(void *obj) {
    PipeEnd *end = obj;
    if (end->is_write == END_BOTH) return ring_poll_read(end->ring) | ring_poll_write(end->ring);
    return end->is_write ? ring_poll_write(end->ring) : ring_poll_read(end->ring);
}

static KernelWaiterQueue *pipe_wait_queue(void *obj, int for_write) {
    (void)for_write;
    PipeEnd *end = obj;
    return &end->ring->waiters;
}

static int pipe_get_flags(void *obj) {
    PipeEnd *end = obj;
    return (int)end->open_flags;
}

static int pipe_set_flags(void *obj, unsigned open_flags) {
    PipeEnd *end = obj;
    end->open_flags = (end->open_flags & KOPEN_ACCMODE) | (open_flags & KOPEN_NONBLOCK);
    return 0;
}

static int pipe_stat(void *obj, KernelStat *out) {
    PipeEnd *end = obj;
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)end->ring;
    out->mode = 0010600u; // S_IFIFO | 0600
    out->nlink = 1;
    out->uid = 1000;
    out->gid = 1000;
    out->blksize = 4096;
    return 0;
}

static void pipe_close(void *obj) {
    PipeEnd *end = obj;
    if (end->is_write == END_BOTH) {
        // The write end goes first, so the ring outlives the first release.
        ring_release(end->ring, 1);
        ring_release(end->ring, 0);
    } else {
        ring_release(end->ring, end->is_write);
    }
    free(end);
}

static int pipe_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(pipe_stat, obj, out, cap);
}

static const KernelFileOps pipe_ops = {
    .scope = KSCOPE_PROCESS,
    .read = pipe_read,
    .write = pipe_write,
    .ioctl = pipe_ioctl,
    .poll_mask = pipe_poll_mask,
    .wait_queue = pipe_wait_queue,
    .set_flags = pipe_set_flags,
    .get_flags = pipe_get_flags,
    .stat = pipe_stat,
    .describe = pipe_describe,
    .close = pipe_close,
};

int kernel_pipe_create(GuestFdTable *table, uint64_t flags, int out_fds[2]) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC))
        return -LINUX_EINVAL;
    PipeRing *ring = ring_new(0);
    if (!ring) return -LINUX_ENOMEM;
    PipeEnd *rd = calloc(1, sizeof(*rd));
    PipeEnd *wr = calloc(1, sizeof(*wr));
    if (!rd || !wr) {
        free(rd);
        free(wr);
        ring->readers = ring->writers = 0;
        kernel_wq_destroy(&ring->waiters);
        kernel_mutex_destroy(&ring->lock);
        free(ring);
        return -LINUX_ENOMEM;
    }
    unsigned nb = (flags & KOPEN_NONBLOCK) ? KOPEN_NONBLOCK : 0;
    unsigned cloexec = (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    *rd = (PipeEnd){.ring = ring, .is_write = 0, .open_flags = KOPEN_RDONLY | nb};
    *wr = (PipeEnd){.ring = ring, .is_write = 1, .open_flags = KOPEN_WRONLY | nb};

    GuestFdResource rres = {.metadata = rd, .kind = GUEST_FILE_KERNEL, .ops = &pipe_ops};
    GuestFdResource wres = {.metadata = wr, .kind = GUEST_FILE_KERNEL, .ops = &pipe_ops};
    int rfd = guest_fd_add(table, rres, cloexec);
    if (rfd < 0) {
        pipe_close(wr);
        return rfd;
    }
    int wfd = guest_fd_add(table, wres, cloexec);
    if (wfd < 0) {
        guest_fd_close(table, rfd);
        return wfd;
    }
    out_fds[0] = rfd;
    out_fds[1] = wfd;
    return 0;
}

// ---- Named pipes (FIFOs) ----

KernelFifo *kernel_fifo_new(void) {
    KernelFifo *fifo = calloc(1, sizeof(*fifo));
    if (!fifo) return NULL;
    kernel_mutex_init(&fifo->lock);
    fifo->refs = 1;
    return fifo;
}

void kernel_fifo_release(KernelFifo *fifo) {
    if (!fifo) return;
    kernel_mutex_lock(&fifo->lock);
    int gone = --fifo->refs == 0;
    kernel_mutex_unlock(&fifo->lock);
    if (gone) fifo_free(fifo);
}

// Whether an end opened for `access` (KOPEN_RDONLY or KOPEN_WRONLY) has its other end: a writer
// that is open or opened since the end was (`opens`, the count when it was), or a reader.
static int fifo_partnered(KernelFifo *fifo, unsigned access, uint64_t opens) {
    kernel_mutex_lock(&fifo->lock);
    int partnered = access == KOPEN_RDONLY ? fifo->writer_opens != opens || (fifo->ring && fifo->ring->writers)
                                           : fifo->reader_opens != opens || (fifo->ring && fifo->ring->readers);
    kernel_mutex_unlock(&fifo->lock);
    return partnered;
}

int kernel_fifo_open(KernelFifo *fifo, unsigned open_flags, const KernelBlockHooks *hooks, GuestFdResource *out) {
    unsigned access = open_flags & KOPEN_ACCMODE;
    if (access == KOPEN_ACCMODE) return -LINUX_EINVAL;
    PipeEnd *end = calloc(1, sizeof(*end));
    if (!end) return -LINUX_ENOMEM;
    kernel_mutex_lock(&fifo->lock);
    PipeRing *ring = fifo->ring;
    if (!ring) {
        if (access == KOPEN_WRONLY && (open_flags & KOPEN_NONBLOCK)) {
            // No reader, so no pipe either.
            kernel_mutex_unlock(&fifo->lock);
            free(end);
            return -LINUX_ENXIO;
        }
        if (!(ring = ring_new(0))) {
            kernel_mutex_unlock(&fifo->lock);
            free(end);
            return -LINUX_ENOMEM;
        }
        ring->readers = ring->writers = 0;
        ring->fifo = fifo;
        fifo->ring = ring;
        ++fifo->refs;
    }
    kernel_mutex_lock(&ring->lock);
    if (access == KOPEN_WRONLY && (open_flags & KOPEN_NONBLOCK) && !ring->readers) {
        kernel_mutex_unlock(&ring->lock);
        kernel_mutex_unlock(&fifo->lock);
        free(end);
        return -LINUX_ENXIO;
    }
    uint64_t opens = access == KOPEN_RDONLY ? fifo->writer_opens : fifo->reader_opens;
    if (access != KOPEN_WRONLY) ++ring->readers, ++fifo->reader_opens;
    if (access != KOPEN_RDONLY) ++ring->writers, ++fifo->writer_opens;
    kernel_mutex_unlock(&ring->lock);
    kernel_mutex_unlock(&fifo->lock);
    kernel_wq_notify(&ring->waiters, GUEST_EVENT_IN | GUEST_EVENT_OUT);

    *end = (PipeEnd){
        .ring = ring,
        .is_write = access == KOPEN_RDWR ? END_BOTH : access == KOPEN_WRONLY,
        .open_flags = access | (open_flags & KOPEN_NONBLOCK),
    };
    *out = (GuestFdResource){.metadata = end, .kind = GUEST_FILE_KERNEL, .ops = &pipe_ops};
    if (access == KOPEN_RDWR || (open_flags & KOPEN_NONBLOCK) || fifo_partnered(fifo, access, opens)) return 0;

    // A blocking open waits for the other end.
    int error = 0;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT};
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wq_add(&ring->waiters, &waiter);
        if (fifo_partnered(fifo, access, opens)) {
            kernel_wq_remove(&ring->waiters, &waiter);
            break;
        }
        if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
        int wait = kernel_blocker_wait_interruptible(&blocker, -1);
        if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
        kernel_wq_remove(&ring->waiters, &waiter);
        if (wait < 0) {
            error = wait;
            break;
        }
    }
    kernel_blocker_destroy(&blocker);
    if (error) pipe_close(end);
    return error;
}

// ---- UnixPairEnd (in-process socketpair) KernelFileOps ----

static int64_t pair_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    UnixPairEnd *end = obj;
    if (end->rd_closed) return 0;
    if (len == 0 && !end->dgram) return 0;
    return ring_try_read(end->rx, buf, len);
}

static int64_t pair_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    UnixPairEnd *end = obj;
    if (end->wr_closed) return -LINUX_EPIPE;
    return ring_try_write(end->tx, buf, len);
}

static int64_t pair_ioctl(void *obj, uint32_t req, void *arg) {
    UnixPairEnd *end = obj;
    if (req == KERNEL_FIONREAD && arg) {
        kernel_mutex_lock(&end->rx->lock);
        int32_t avail = (int32_t)end->rx->used;
        kernel_mutex_unlock(&end->rx->lock);
        memcpy(arg, &avail, sizeof(avail));
        return 0;
    }
    return -LINUX_ENOTTY;
}

static uint32_t pair_poll_mask(void *obj) {
    UnixPairEnd *end = obj;
    uint32_t rm = end->rd_closed ? (GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP)
                                 : ring_poll_read(end->rx);
    uint32_t wm = end->wr_closed ? GUEST_EVENT_OUT : ring_poll_write(end->tx);
    return rm | wm;
}

static KernelWaiterQueue *pair_wait_queue(void *obj, int for_write) {
    UnixPairEnd *end = obj;
    if (for_write) return end->tx ? &end->tx->waiters : NULL;
    return end->rx ? &end->rx->waiters : NULL;
}

static int pair_get_flags(void *obj) {
    UnixPairEnd *end = obj;
    return (int)end->open_flags;
}

static int pair_set_flags(void *obj, unsigned open_flags) {
    UnixPairEnd *end = obj;
    end->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return 0;
}

static int pair_stat(void *obj, KernelStat *out) {
    UnixPairEnd *end = obj;
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)end;
    out->mode = 0140777u; // S_IFSOCK | 0777
    out->nlink = 1;
    out->uid = 1000;
    out->gid = 1000;
    out->blksize = 4096;
    return 0;
}

static int pair_shutdown(void *obj, int how) {
    UnixPairEnd *end = obj;
    if (how < 0 || how > 2) return -LINUX_EINVAL;
    if ((how == 0 || how == 2) && !end->rd_closed) {
        end->rd_closed = 1;
        ring_release(end->rx, 0);
        end->rx = NULL;
    }
    if ((how == 1 || how == 2) && !end->wr_closed) {
        end->wr_closed = 1;
        ring_release(end->tx, 1);
        end->tx = NULL;
    }
    return 0;
}

static void pair_close(void *obj) {
    UnixPairEnd *end = obj;
    if (end->rx) ring_release(end->rx, 0);
    if (end->tx) ring_release(end->tx, 1);
    free(end);
}

static int pair_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(pair_stat, obj, out, cap);
}

static const KernelFileOps pair_ops = {
    .scope = KSCOPE_PROCESS,
    .read = pair_read,
    .write = pair_write,
    .ioctl = pair_ioctl,
    .poll_mask = pair_poll_mask,
    .wait_queue = pair_wait_queue,
    .set_flags = pair_set_flags,
    .get_flags = pair_get_flags,
    .stat = pair_stat,
    .shutdown = pair_shutdown,
    .describe = pair_describe,
    .close = pair_close,
};

int kernel_socketpair_create(GuestFdTable *table, int sock_type, uint64_t flags, int out_fds[2]) {
    int base_type = sock_type & 0xff;
    if (base_type != 1 && base_type != 2) return -LINUX_ESOCKTNOSUPPORT;
    int dgram = (base_type == 2);
    PipeRing *a_to_b = ring_new(dgram);
    PipeRing *b_to_a = ring_new(dgram);
    UnixPairEnd *end0 = calloc(1, sizeof(*end0));
    UnixPairEnd *end1 = calloc(1, sizeof(*end1));
    if (!a_to_b || !b_to_a || !end0 || !end1) {
        free(end0);
        free(end1);
        if (a_to_b) { kernel_wq_destroy(&a_to_b->waiters); kernel_mutex_destroy(&a_to_b->lock); free(a_to_b); }
        if (b_to_a) { kernel_wq_destroy(&b_to_a->waiters); kernel_mutex_destroy(&b_to_a->lock); free(b_to_a); }
        return -LINUX_ENOMEM;
    }
    unsigned nb = (flags & KOPEN_NONBLOCK) ? KOPEN_NONBLOCK : 0;
    unsigned cloexec = (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    *end0 = (UnixPairEnd){.rx = b_to_a, .tx = a_to_b, .dgram = dgram, .open_flags = KOPEN_RDWR | nb};
    *end1 = (UnixPairEnd){.rx = a_to_b, .tx = b_to_a, .dgram = dgram, .open_flags = KOPEN_RDWR | nb};

    GuestFdResource r0 = {.metadata = end0, .kind = GUEST_FILE_KERNEL, .ops = &pair_ops};
    GuestFdResource r1 = {.metadata = end1, .kind = GUEST_FILE_KERNEL, .ops = &pair_ops};
    int fd0 = guest_fd_add(table, r0, cloexec);
    if (fd0 < 0) {
        pair_close(end1);
        return fd0;
    }
    int fd1 = guest_fd_add(table, r1, cloexec);
    if (fd1 < 0) {
        guest_fd_close(table, fd0);
        return fd1;
    }
    out_fds[0] = fd0;
    out_fds[1] = fd1;
    return 0;
}

// ---- Unified blocking/nonblocking read & write over KernelFileOps + WaiterQueue ----

int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks) {
    if (!resource.ops || !resource.ops->read) return -LINUX_EBADF;
    unsigned flags = resource.ops->get_flags ? (unsigned)resource.ops->get_flags(resource.metadata) : 0;
    int64_t res = resource.ops->read(resource.metadata, buf, len, flags);
    if (res != -LINUX_EAGAIN || (flags & KOPEN_NONBLOCK)) return res;

    KernelWaiterQueue *wq = resource.ops->wait_queue ? resource.ops->wait_queue(resource.metadata, 0) : NULL;
    if (!wq) return -LINUX_EAGAIN;

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    for (;;) {
        KernelWaiter w = {
            .blocker = &blocker,
            .interest_mask = GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR,
        };
        kernel_blocker_reset(&blocker);
        kernel_wq_add(wq, &w);
        flags = resource.ops->get_flags ? (unsigned)resource.ops->get_flags(resource.metadata) : 0;
        res = resource.ops->read(resource.metadata, buf, len, flags);
        if (res != -LINUX_EAGAIN || (flags & KOPEN_NONBLOCK)) {
            kernel_wq_remove(wq, &w);
            break;
        }
        int64_t deadline = resource.ops->next_deadline_ns
                               ? resource.ops->next_deadline_ns(resource.metadata)
                               : -1;
        if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
        int wait_rc = kernel_blocker_wait_interruptible(&blocker, deadline);
        if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
        kernel_wq_remove(wq, &w);
        if (wait_rc < 0 && wait_rc != -LINUX_ETIMEDOUT) {
            res = wait_rc;
            break;
        }
    }
    kernel_blocker_destroy(&blocker);
    return res;
}

int64_t kernel_file_write(GuestFdResource resource, const void *buf, size_t len, const KernelBlockHooks *hooks) {
    if (!resource.ops || !resource.ops->write) return -LINUX_EBADF;
    unsigned flags = resource.ops->get_flags ? (unsigned)resource.ops->get_flags(resource.metadata) : 0;
    int64_t res = resource.ops->write(resource.metadata, buf, len, flags);
    if (res != -LINUX_EAGAIN || (flags & KOPEN_NONBLOCK)) return res;

    KernelWaiterQueue *wq = resource.ops->wait_queue ? resource.ops->wait_queue(resource.metadata, 1) : NULL;
    if (!wq) return -LINUX_EAGAIN;

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    for (;;) {
        KernelWaiter w = {
            .blocker = &blocker,
            .interest_mask = GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP,
        };
        kernel_blocker_reset(&blocker);
        kernel_wq_add(wq, &w);
        flags = resource.ops->get_flags ? (unsigned)resource.ops->get_flags(resource.metadata) : 0;
        res = resource.ops->write(resource.metadata, buf, len, flags);
        if (res != -LINUX_EAGAIN || (flags & KOPEN_NONBLOCK)) {
            kernel_wq_remove(wq, &w);
            break;
        }
        if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
        int wait_rc = kernel_blocker_wait_interruptible(&blocker, -1);
        if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
        kernel_wq_remove(wq, &w);
        if (wait_rc < 0) {
            res = wait_rc;
            break;
        }
    }
    kernel_blocker_destroy(&blocker);
    return res;
}
