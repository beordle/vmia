#include "core/event/pipe.h"
#include "core/event/shared_pipe.h"
#include "core/errno_map.h"
#include "core/fd/fd_events.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    KernelMutex lock; // Level 5
    KernelWaiterQueue waiters; // Level 7
    KernelPipeData data;
    int readers;
    int writers;
    struct KernelFifo *fifo; // the named pipe this is the pipe of, or NULL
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

static PipeRing *ring_new(void) {
    PipeRing *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    kernel_mutex_init(&r->lock);
    kernel_wq_init(&r->waiters);
    r->readers = 1;
    r->writers = 1;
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

int64_t kernel_pipe_put(KernelPipeData *data, int readers, const void *src, size_t size) {
    if (!readers) return -LINUX_EPIPE;
    if (!size) return 0;
    size_t space = KERNEL_PIPE_CAP - data->used;
    if (!space || (size <= KERNEL_PIPE_BUF && space < size)) return -LINUX_EAGAIN;
    size_t count = size < space ? size : space;
    size_t tail = (data->head + data->used) & (KERNEL_PIPE_CAP - 1);
    size_t first = KERNEL_PIPE_CAP - tail;
    if (first > count) first = count;
    memcpy(data->bytes + tail, src, first);
    if (count > first) memcpy(data->bytes, (const uint8_t *)src + first, count - first);
    data->used += (uint32_t)count;
    return (int64_t)count;
}

int64_t kernel_pipe_take(KernelPipeData *data, int writers, void *dst, size_t size) {
    if (!data->used) return writers ? -LINUX_EAGAIN : 0;
    size_t count = data->used < size ? data->used : size;
    size_t first = KERNEL_PIPE_CAP - data->head;
    if (first > count) first = count;
    if (dst) {
        memcpy(dst, data->bytes + data->head, first);
        if (count > first) memcpy((uint8_t *)dst + first, data->bytes, count - first);
    }
    data->head = (data->head + (uint32_t)count) & (KERNEL_PIPE_CAP - 1);
    data->used -= (uint32_t)count;
    return (int64_t)count;
}

static int64_t ring_try_read(PipeRing *r, void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    int64_t got = kernel_pipe_take(&r->data, r->writers, buf, len);
    kernel_mutex_unlock(&r->lock);
    if (got > 0) kernel_wq_notify(&r->waiters, GUEST_EVENT_OUT);
    return got;
}

static int64_t ring_try_write(PipeRing *r, const void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    int64_t put = kernel_pipe_put(&r->data, r->readers, buf, len);
    kernel_mutex_unlock(&r->lock);
    if (put > 0) kernel_wq_notify(&r->waiters, GUEST_EVENT_IN);
    return put;
}

static uint32_t ring_poll_read(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    uint32_t mask = (r->data.used > 0 ? GUEST_EVENT_IN : 0) |
                    (r->writers == 0 ? (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP) : 0);
    kernel_mutex_unlock(&r->lock);
    return mask;
}

static uint32_t ring_poll_write(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    uint32_t mask = (r->readers == 0)
                        ? GUEST_EVENT_ERR
                        : ((KERNEL_PIPE_CAP - r->data.used > 0) ? GUEST_EVENT_OUT : 0);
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
        int32_t avail = (int32_t)end->ring->data.used;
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
    PipeRing *ring = ring_new();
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
        if (!(ring = ring_new())) {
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
    // The other end open now partners this one, even if it closes before this open looks again.
    int partnered = access == KOPEN_RDONLY ? ring->writers > 0 : ring->readers > 0;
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
    if (access == KOPEN_RDWR || (open_flags & KOPEN_NONBLOCK) || partnered || fifo_partnered(fifo, access, opens))
        return 0;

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

// ---- Unified blocking/nonblocking read & write over KernelFileOps + WaiterQueue ----

int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks) {
    if (!resource.ops || !resource.ops->read) return -LINUX_EBADF;
    if (resource.ops->waits) return resource.ops->read(resource.metadata, buf, len, 0);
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
    if (resource.ops && resource.ops->no_stream_write) return -LINUX_EINVAL;
    if (!resource.ops || !resource.ops->write) return -LINUX_EBADF;
    if (resource.ops->waits) return resource.ops->write(resource.metadata, buf, len, 0);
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
