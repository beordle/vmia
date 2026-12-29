#include "core/event/pipe.h"
#include "core/event/shared_pipe.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/event/park.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    KernelMutex lock; // Level 5
    KernelWaiterQueue waiters; // Level 7
    KernelPipeData data;
    uint64_t occupied[(KERNEL_PIPE_PAGES + 63) / 64];
    uint8_t *bytes;
    // Kept at the high-water mark so shrinking does not move still-occupied page slots.
    uint32_t allocated;
    uint16_t mode;
    int readers;
    int writers;
    uint64_t writer_opens;
    struct KernelFifo *fifo; // the named pipe this is the pipe of, or NULL
} PipeRing;

// An end of a pipe: is_write is 0 for the read end, 1 for the write end, and END_BOTH for a
// FIFO opened O_RDWR, which is both.
enum { END_BOTH = 2 };

typedef struct {
    PipeRing *ring;
    int is_write;
    unsigned open_flags;
    uint64_t writer_opens;
    uint8_t had_writer;
    GuestFdResource inode;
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
    r->bytes = malloc(KERNEL_PIPE_CAP);
    if (!r->bytes) {
        free(r);
        return NULL;
    }
    r->allocated = KERNEL_PIPE_CAP;
    r->mode = KERNEL_PIPE_DEFAULT_MODE;
    kernel_mutex_init(&r->lock);
    kernel_wq_init(&r->waiters);
    r->readers = 1;
    r->writers = 1;
    return r;
}

static void ring_free(PipeRing *ring) {
    kernel_wq_destroy(&ring->waiters);
    kernel_mutex_destroy(&ring->lock);
    free(ring->bytes);
    free(ring);
}

static void fifo_free(KernelFifo *fifo) {
    kernel_mutex_destroy(&fifo->lock);
    free(fifo);
}

// Whether the ring went with this release (its last end).
static int ring_release(PipeRing *r, int is_write) {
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
    if (destroy) ring_free(r);
    if (fifo_gone) fifo_free(fifo);
    return destroy;
}

static uint16_t pipe_buffer_at(const KernelPipeData *data, unsigned relative) {
    return (data->first + relative) % KERNEL_PIPE_PAGES;
}

// The pool's map of pages is shared by every pipe that takes pages from it: an instance's pipes,
// each under its own lock (shared_pipe.c), take and give back pages at once. So a page is claimed
// with an atomic OR that must find its bit clear, and given back with an atomic AND.
static int claim_pipe_page(const KernelPipeStorage *storage) {
    for (unsigned offset = 0; offset < storage->pages; offset += 64) {
        uint64_t *word = &storage->occupied[offset / 64];
        for (uint64_t free = ~__atomic_load_n(word, __ATOMIC_RELAXED); free; free &= free - 1) {
            unsigned bit = (unsigned)__builtin_ctzll(free);
            if (offset + bit >= storage->pages) break;
            uint64_t mask = UINT64_C(1) << bit;
            if (!(__atomic_fetch_or(word, mask, __ATOMIC_ACQ_REL) & mask)) return (int)(offset + bit);
        }
    }
    return -LINUX_ENOMEM;
}

static void release_pipe_page(const KernelPipeStorage *storage, unsigned page) {
    __atomic_fetch_and(&storage->occupied[page / 64], ~(UINT64_C(1) << (page % 64)), __ATOMIC_RELEASE);
}

// A page for the queue's next buffer, and one back from its last. The queue keeps one page it gave
// back, as Linux's pipe does (tmp_page): a pipe written and read a message at a time then never
// touches the pool's map, which every process with a pipe of its own would otherwise write at once
// (tests/linux/pipe_parallel.c). A page is kept only by a queue that is not full, so a queue never
// holds more pages than the capacity it has reserved.
static int take_pipe_page(KernelPipeData *data, const KernelPipeStorage *storage) {
    if (!data->spare) return claim_pipe_page(storage);
    int page = data->spare - 1;
    data->spare = 0;
    return page;
}

static void give_pipe_page(KernelPipeData *data, const KernelPipeStorage *storage, unsigned page) {
    if (data->spare) release_pipe_page(storage, page);
    else data->spare = (uint16_t)(page + 1);
}

void kernel_pipe_trim(KernelPipeData *data, const KernelPipeStorage *storage) {
    if (data->spare) release_pipe_page(storage, data->spare - 1u);
    data->spare = 0;
}

// Commits the pool up to the end of `page`. Two pipes may commit the same bytes at once: a commit
// of committed memory changes nothing, and the mark only grows.
static int pipe_commit_page(const KernelPipeStorage *storage, unsigned page) {
    if (storage->chunks) {
        unsigned idx = page / KERNEL_PIPE_CHUNK_PAGES;
        if (__atomic_load_n(&storage->chunks[idx], __ATOMIC_ACQUIRE)) return 0;
        uint8_t *fresh = malloc((size_t)KERNEL_PIPE_CHUNK_PAGES * KERNEL_PIPE_BUF);
        if (!fresh) return -LINUX_ENOMEM;
        uint8_t *expected = NULL;
        if (!__atomic_compare_exchange_n(&storage->chunks[idx], &expected, fresh, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            free(fresh);
        }
        return 0;
    }
    uint32_t end = (page + 1) * KERNEL_PIPE_BUF;
    if (!storage->commit) return 0;
    uint32_t committed = __atomic_load_n(storage->committed_bytes, __ATOMIC_ACQUIRE);
    if (end <= committed) return 0;
    int error = storage->commit(storage->bytes + committed, end - committed);
    if (error) return error;
    while (committed < end && !__atomic_compare_exchange_n(storage->committed_bytes, &committed, end, 0,
                                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
    return 0;
}

int kernel_pipe_append_buffer(KernelPipeData *data, const KernelPipeStorage *storage, uint16_t begin, uint16_t end,
                              const void *bytes) {
    int page = take_pipe_page(data, storage);
    if (page < 0) return page;
    int error = pipe_commit_page(storage, (unsigned)page);
    if (error) {
        release_pipe_page(storage, (unsigned)page);
        return error;
    }
    memcpy(kernel_pipe_page_ptr(storage, (unsigned)page) + begin, bytes, end - begin);
    unsigned tail = pipe_buffer_at(data, data->count++);
    data->buffers[tail] = (KernelPipeBuffer){.page = (uint16_t)page, .begin = begin, .end = end};
    data->used += end - begin;
    return 0;
}

int64_t kernel_pipe_put(KernelPipeData *data, const KernelPipeStorage *storage, int readers, const void *src, size_t size) {
    if (!size) return 0;
    if (!readers) return -LINUX_EPIPE;
    const uint8_t *input = src;
    size_t moved = 0;
    // Merge the leading partial page of a write into the last buffer when it fits.
    size_t partial = size % KERNEL_PIPE_BUF;
    if (partial && data->count) {
        KernelPipeBuffer *last = &data->buffers[pipe_buffer_at(data, data->count - 1)];
        if (last->end + partial <= KERNEL_PIPE_BUF) {
            memcpy(kernel_pipe_page_ptr(storage, last->page) + last->end, input, partial);
            last->end += (uint16_t)partial;
            moved = partial;
            data->used += (uint32_t)partial;
        }
    }
    int error = -LINUX_EAGAIN;
    while (moved < size && !kernel_pipe_data_full(data)) {
        size_t chunk = size - moved;
        if (chunk > KERNEL_PIPE_BUF) chunk = KERNEL_PIPE_BUF;
        error = kernel_pipe_append_buffer(data, storage, 0, (uint16_t)chunk, input + moved);
        if (error) break;
        moved += chunk;
    }
    return moved ? (int64_t)moved : error;
}

// Copies `count` bytes of the queue, from `skip` bytes into it.
static void pipe_copy(const KernelPipeData *data, const KernelPipeStorage *storage, void *dst, size_t count, size_t skip) {
    uint8_t *out = dst;
    for (unsigned i = 0; count; ++i) {
        const KernelPipeBuffer *buf = &data->buffers[pipe_buffer_at(data, i)];
        size_t chunk = buf->end - buf->begin;
        if (skip >= chunk) {
            skip -= chunk;
            continue;
        }
        chunk -= skip;
        if (chunk > count) chunk = count;
        memcpy(out, kernel_pipe_page_ptr(storage, buf->page) + buf->begin + skip, chunk);
        skip = 0;
        out += chunk;
        count -= chunk;
    }
}

int64_t kernel_pipe_peek(const KernelPipeData *data, const KernelPipeStorage *storage, int writers, void *dst,
                         size_t size, size_t skip) {
    if (data->used <= skip) return writers ? -LINUX_EAGAIN : 0;
    size_t count = data->used - skip < size ? data->used - skip : size;
    pipe_copy(data, storage, dst, count, skip);
    return (int64_t)count;
}

int64_t kernel_pipe_room(const KernelPipeData *data, int readers) {
    if (!readers) return -LINUX_EPIPE;
    if (kernel_pipe_data_full(data)) return -LINUX_EAGAIN;
    return (int64_t)(kernel_pipe_data_capacity(data) / KERNEL_PIPE_BUF - data->count) * KERNEL_PIPE_BUF;
}

int64_t kernel_pipe_link(KernelPipeData *from, const KernelPipeStorage *from_storage, int writers, KernelPipeData *to,
                         const KernelPipeStorage *to_storage, int readers, size_t size, int move) {
    if (!readers) return -LINUX_EPIPE;
    if (!from->used) return writers ? -LINUX_EAGAIN : 0;
    size_t linked = 0;
    int error = -LINUX_EAGAIN;
    for (unsigned i = 0; i < from->count && linked < size && !kernel_pipe_data_full(to); ++i) {
        const KernelPipeBuffer *buf = &from->buffers[pipe_buffer_at(from, i)];
        size_t chunk = buf->end - buf->begin;
        if (chunk > size - linked) chunk = size - linked;
        error = kernel_pipe_append_buffer(to, to_storage, buf->begin, (uint16_t)(buf->begin + chunk),
                                          kernel_pipe_page_ptr(from_storage, buf->page) + buf->begin);
        if (error) break;
        linked += chunk;
    }
    if (move && linked) kernel_pipe_take(from, from_storage, writers, NULL, linked);
    return linked ? (int64_t)linked : error;
}

int64_t kernel_pipe_take(KernelPipeData *data, const KernelPipeStorage *storage, int writers, void *dst, size_t size) {
    if (!data->used) return writers ? -LINUX_EAGAIN : 0;
    size_t count = data->used < size ? data->used : size;
    if (dst) pipe_copy(data, storage, dst, count, 0);
    size_t left = count;
    while (left) {
        KernelPipeBuffer *buf = &data->buffers[data->first];
        size_t chunk = buf->end - buf->begin;
        if (left < chunk) {
            buf->begin += (uint16_t)left;
            break;
        }
        left -= chunk;
        give_pipe_page(data, storage, buf->page);
        data->first = pipe_buffer_at(data, 1);
        --data->count;
    }
    data->used -= (uint32_t)count;
    return (int64_t)count;
}

static KernelPipeStorage ring_storage(PipeRing *ring) {
    return (KernelPipeStorage){.bytes = ring->bytes, .occupied = ring->occupied,
                               .pages = ring->allocated / KERNEL_PIPE_BUF};
}

static int64_t ring_try_read(PipeRing *r, void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    const KernelPipeStorage storage = ring_storage(r);
    int was_full = kernel_pipe_data_full(&r->data);
    int64_t got = kernel_pipe_take(&r->data, &storage, r->writers, buf, len);
    int wake_writer = was_full && !kernel_pipe_data_full(&r->data);
    kernel_mutex_unlock(&r->lock);
    if (wake_writer) kernel_wq_notify(&r->waiters, GUEST_EVENT_OUT);
    return got;
}

static int64_t ring_try_write(PipeRing *r, const void *buf, size_t len) {
    kernel_mutex_lock(&r->lock);
    const KernelPipeStorage storage = ring_storage(r);
    int64_t put = kernel_pipe_put(&r->data, &storage, r->readers, buf, len);
    kernel_mutex_unlock(&r->lock);
    if (put > 0) kernel_wq_notify(&r->waiters, GUEST_EVENT_IN);
    return put;
}

static int64_t ring_peek(PipeRing *r, void *buf, size_t len, size_t skip) {
    kernel_mutex_lock(&r->lock);
    const KernelPipeStorage storage = ring_storage(r);
    int64_t got = kernel_pipe_peek(&r->data, &storage, r->writers, buf, len, skip);
    kernel_mutex_unlock(&r->lock);
    return got;
}

static int64_t ring_room(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    int64_t room = kernel_pipe_room(&r->data, r->readers);
    kernel_mutex_unlock(&r->lock);
    return room;
}

static uint32_t ring_poll_read(PipeRing *r, const PipeEnd *end) {
    kernel_mutex_lock(&r->lock);
    int saw_writer = end->had_writer || r->writer_opens != end->writer_opens;
    uint32_t mask = (r->data.used > 0 ? GUEST_EVENT_IN : 0) |
                    (r->writers == 0 && saw_writer ? (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP) : 0);
    kernel_mutex_unlock(&r->lock);
    return mask;
}

uint32_t kernel_pipe_write_ready(const KernelPipeData *data, int readers) {
    return (kernel_pipe_data_full(data) ? 0 : GUEST_EVENT_OUT) | (readers ? 0 : GUEST_EVENT_ERR);
}

static uint32_t ring_poll_write(PipeRing *r) {
    kernel_mutex_lock(&r->lock);
    uint32_t mask = kernel_pipe_write_ready(&r->data, r->readers != 0);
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
    int64_t result = ring_try_write(end->ring, buf, len);
    if (result == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    return result;
}

static int64_t pipe_peek(void *obj, void *buf, size_t len, size_t skip) {
    PipeEnd *end = obj;
    if (end->is_write == 1) return -LINUX_EBADF;
    return len ? ring_peek(end->ring, buf, len, skip) : 0;
}

static int64_t pipe_drop(void *obj, size_t len) { return pipe_read(obj, NULL, len, 0); }

// Two rings' locks are taken in the order of their addresses: no other path holds two (Level 5).
static int64_t pipe_link(void *obj, void *target, size_t size, int move) {
    PipeEnd *from = obj, *to = target;
    if (from->is_write == 1 || to->is_write == 0) return -LINUX_EBADF;
    PipeRing *source = from->ring, *sink = to->ring;
    if (source == sink) return -LINUX_EINVAL;
    PipeRing *first = (uintptr_t)source < (uintptr_t)sink ? source : sink;
    PipeRing *second = first == source ? sink : source;
    kernel_mutex_lock(&first->lock);
    kernel_mutex_lock(&second->lock);
    const KernelPipeStorage from_storage = ring_storage(source), to_storage = ring_storage(sink);
    int was_full = kernel_pipe_data_full(&source->data);
    int64_t linked = kernel_pipe_link(&source->data, &from_storage, source->writers, &sink->data, &to_storage,
                                      sink->readers, size, move);
    int wake_writer = was_full && !kernel_pipe_data_full(&source->data);
    kernel_mutex_unlock(&second->lock);
    kernel_mutex_unlock(&first->lock);
    if (linked > 0) kernel_wq_notify(&sink->waiters, GUEST_EVENT_IN);
    if (wake_writer) kernel_wq_notify(&source->waiters, GUEST_EVENT_OUT);
    if (linked == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    return linked;
}

static int64_t pipe_room(void *obj) {
    PipeEnd *end = obj;
    if (end->is_write == 0) return -LINUX_EBADF;
    int64_t room = ring_room(end->ring);
    if (room == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    return room;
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
    uint32_t ready = end->is_write ? ring_poll_write(end->ring) : ring_poll_read(end->ring, end);
    if (end->is_write == END_BOTH) ready |= ring_poll_read(end->ring, end);
    return guest_poll_with_normal(ready);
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
    end->open_flags = (end->open_flags & ~KERNEL_PIPE_SETFL_FLAGS) | (open_flags & KERNEL_PIPE_SETFL_FLAGS);
    return 0;
}

static int pipe_stat(void *obj, KernelStat *out) {
    PipeEnd *end = obj;
    if (end->inode.ops) return end->inode.ops->stat(end->inode.metadata, out);
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)end->ring;
    kernel_mutex_lock(&end->ring->lock);
    out->mode = 0010000u | end->ring->mode;
    kernel_mutex_unlock(&end->ring->lock);
    out->nlink = 1;
    out->uid = 1000;
    out->gid = 1000;
    out->blksize = 4096;
    return 0;
}

void kernel_pipefs_stat(KernelStatfs *out) {
    enum { STATFS_FLAGS_VALID = 0x20 };
    *out = (KernelStatfs){.f_type = KERNEL_PIPEFS_MAGIC, .f_bsize = 4096, .f_namelen = 255, .f_frsize = 4096,
                          .f_flags = STATFS_FLAGS_VALID};
}

static int pipe_statfs(void *obj, KernelStatfs *out) {
    const PipeEnd *end = obj;
    if (end->inode.ops) return end->inode.ops->statfs(end->inode.metadata, out);
    if (!end->ring->fifo) kernel_pipefs_stat(out);
    return 0;
}

static int pipe_chmod(void *obj, uint32_t mode) {
    PipeEnd *end = obj;
    if (end->inode.ops) return end->inode.ops->chmod(end->inode.metadata, mode);
    if (end->ring->fifo) return -LINUX_EPERM;
    kernel_mutex_lock(&end->ring->lock);
    end->ring->mode = (uint16_t)(mode & 07777u);
    kernel_mutex_unlock(&end->ring->lock);
    return 0;
}

int64_t kernel_pipe_fixed_capacity(uint32_t capacity, uint32_t size) {
    if (size && size != capacity) return -LINUX_EOPNOTSUPP;
    return capacity;
}

static int64_t pipe_capacity(void *obj, uint32_t size) {
    PipeEnd *end = obj;
    PipeRing *ring = end->ring;
    if (size > KERNEL_PIPE_MAX_CAPACITY) return -LINUX_EPERM;
    kernel_mutex_lock(&ring->lock);
    if (size) {
        if (ring->data.count > size / KERNEL_PIPE_BUF) {
            kernel_mutex_unlock(&ring->lock);
            return -LINUX_EBUSY;
        }
        if (size > ring->allocated) {
            uint8_t *bytes = realloc(ring->bytes, size);
            if (!bytes) {
                kernel_mutex_unlock(&ring->lock);
                return -LINUX_ENOMEM;
            }
            ring->bytes = bytes;
            ring->allocated = size;
        }
        ring->data.capacity = size;
    }
    uint32_t capacity = kernel_pipe_data_capacity(&ring->data);
    kernel_mutex_unlock(&ring->lock);
    if (size) kernel_wq_notify(&ring->waiters, GUEST_EVENT_OUT);
    return capacity;
}

static void pipe_close(void *obj) {
    PipeEnd *end = obj;
    if (end->is_write == END_BOTH) {
        // The write end goes first, so the ring outlives the first release: this end is a reader.
        int gone = ring_release(end->ring, 1);
        assert(!gone);
        (void)gone;
        ring_release(end->ring, 0);
    } else {
        ring_release(end->ring, end->is_write);
    }
    guest_resource_close(end->inode);
    free(end);
}

// The in-memory pipe (tmpfs FIFOs, socketpair-less hosts) is the process's own: the child has a copy
// (guest pipes of forking workers are the instance's, decision D2, refactor/07-instance.md 7.3).
// The parent's threads that waited on it are not in the child.
static int pipe_after_fork(void *obj, int in_child) {
    if (in_child) kernel_wq_forked(&((PipeEnd *)obj)->ring->waiters);
    return 0;
}

static int pipe_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(pipe_stat, obj, out, cap);
}

// The ring is under its own lock (PipeRing.lock): threads of a process use one end at once.
static const KernelFileOps pipe_ops = {
    .scope = KSCOPE_PROCESS,
    .concurrent = 1,
    .after_fork = pipe_after_fork,
    .read = pipe_read,
    .write = pipe_write,
    .pipe_peek = pipe_peek,
    .pipe_drop = pipe_drop,
    .pipe_link = pipe_link,
    .pipe_room = pipe_room,
    .ioctl = pipe_ioctl,
    .poll_mask = pipe_poll_mask,
    .wait_queue = pipe_wait_queue,
    .set_flags = pipe_set_flags,
    .get_flags = pipe_get_flags,
    .stat = pipe_stat,
    .statfs = pipe_statfs,
    .chmod = pipe_chmod,
    .pipe_capacity = pipe_capacity,
    .describe = pipe_describe,
    .close = pipe_close,
};

void kernel_fifo_set_inode(GuestFdResource *end, GuestFdResource inode) {
    ((PipeEnd *)end->metadata)->inode = inode;
}

const GuestFdResource *kernel_fifo_inode(const GuestFdResource *end) {
    if (end->ops != &pipe_ops) return NULL;
    const PipeEnd *pipe = end->metadata;
    return pipe->inode.ops ? &pipe->inode : NULL;
}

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
        ring_free(ring);
        return -LINUX_ENOMEM;
    }
    unsigned nb = (flags & KOPEN_NONBLOCK) ? KOPEN_NONBLOCK : 0;
    unsigned cloexec = (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    *rd = (PipeEnd){.ring = ring, .is_write = 0, .open_flags = KOPEN_RDONLY | nb, .had_writer = 1};
    *wr = (PipeEnd){.ring = ring, .is_write = 1, .open_flags = KOPEN_WRONLY | nb, .had_writer = 1};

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

// A blocking open that waits for the other end where the call may park (core/event/park.h): the
// end it opened stays open, the call's (kernel_park_keep), and with it the count of the other
// side's opens it waits to change; the run again takes both back.
static int fifo_park(KernelTask *task, KernelFifo *fifo, PipeEnd *end, unsigned access, uint64_t opens) {
    int error = kernel_park_keep(task, end, pipe_close, fifo);
    if (error) return error;
    KernelParkWait *wait = kernel_park_reserve(task, 1);
    if (!wait) {
        pipe_close(kernel_park_reclaim(task, fifo));
        return -LINUX_ENOMEM;
    }
    wait->waiter.interest_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT;
    wait->queue = &end->ring->waiters;
    kernel_wq_add(wait->queue, &wait->waiter);
    int64_t parked = fifo_partnered(fifo, access, opens) ? 0 : kernel_park_hold(task, 1, 0, NULL, -1);
    if (parked != KERNEL_PARK) {
        if (!parked) kernel_park_drop(wait, 1);
        kernel_park_reclaim(task, fifo);
        if (parked) pipe_close(end);
        return (int)parked;
    }
    kernel_park_progress(task, (int64_t)opens + 1);
    return KERNEL_PARK;
}

int kernel_fifo_open(KernelFifo *fifo, unsigned open_flags, const KernelBlockHooks *hooks, GuestFdResource *out) {
    unsigned access = open_flags & KOPEN_ACCMODE;
    if (access == KOPEN_ACCMODE) return -LINUX_EINVAL;
    KernelTask *task = kernel_current;
    PipeEnd *again = kernel_park_may(task) ? kernel_park_reclaim(task, fifo) : NULL;
    if (again) {
        // The open parked: its end is open, and it waits for the other side's opens to change.
        *out = (GuestFdResource){.metadata = again, .kind = GUEST_FILE_KERNEL, .ops = &pipe_ops};
        uint64_t opens = (uint64_t)kernel_park_redo(task) - 1;
        if (fifo_partnered(fifo, access, opens)) return 0;
        return fifo_park(task, fifo, again, access, opens);
    }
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
    uint64_t ring_writer_opens = ring->writer_opens;
    uint8_t had_writer = (uint8_t)(access != KOPEN_RDONLY || ring->writers > 0);
    // The other end open now partners this one, even if it closes before this open looks again.
    int partnered = access == KOPEN_RDONLY ? ring->writers > 0 : ring->readers > 0;
    if (access != KOPEN_WRONLY) ++ring->readers, ++fifo->reader_opens;
    if (access != KOPEN_RDONLY) ++ring->writers, ++ring->writer_opens, ++fifo->writer_opens;
    kernel_mutex_unlock(&ring->lock);
    kernel_mutex_unlock(&fifo->lock);
    kernel_wq_notify(&ring->waiters, GUEST_EVENT_IN | GUEST_EVENT_OUT);

    *end = (PipeEnd){
        .ring = ring,
        .is_write = access == KOPEN_RDWR ? END_BOTH : access == KOPEN_WRONLY,
        .open_flags = access | KOPEN_LARGEFILE | (open_flags & KERNEL_PIPE_SETFL_FLAGS),
        .writer_opens = ring_writer_opens,
        .had_writer = had_writer,
    };
    *out = (GuestFdResource){.metadata = end, .kind = GUEST_FILE_KERNEL, .ops = &pipe_ops};
    if (access == KOPEN_RDWR || (open_flags & KOPEN_NONBLOCK) || partnered || fifo_partnered(fifo, access, opens))
        return 0;

    // A blocking open waits for the other end.
    if (kernel_park_may(task)) return fifo_park(task, fifo, end, access, opens);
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

// One attempt of a transfer: its result, and whether the file does not block.
static int64_t attempt(GuestFdResource resource, KernelFileTransfer how, void *buf, size_t len, int *nonblock) {
    unsigned flags = resource.ops->get_flags ? (unsigned)resource.ops->get_flags(resource.metadata) : 0;
    *nonblock = (flags & KOPEN_NONBLOCK) != 0;
    switch (how) {
    case KERNEL_FILE_WRITE: return resource.ops->write(resource.metadata, buf, len, flags);
    case KERNEL_FILE_PEEK: return resource.ops->pipe_peek(resource.metadata, buf, len, 0);
    case KERNEL_FILE_ROOM: return resource.ops->pipe_room(resource.metadata);
    default: return resource.ops->read(resource.metadata, buf, len, flags);
    }
}

// A transfer that blocks until the file's queue says it may go on. Where the current call may
// park (core/event/park.h), it leaves the thread's waiter on the queue and returns KERNEL_PARK;
// else it sleeps here, letting go of the locks `hooks` names meanwhile.
static int64_t blocking_transfer(GuestFdResource resource, KernelFileTransfer how, void *buf, size_t len,
                                 const KernelBlockHooks *hooks) {
    int nonblock, writing = how == KERNEL_FILE_WRITE || how == KERNEL_FILE_ROOM;
    int64_t res = attempt(resource, how, buf, len, &nonblock);
    if (res != -LINUX_EAGAIN || nonblock) return res;
    KernelWaiterQueue *wq = resource.ops->wait_queue ? resource.ops->wait_queue(resource.metadata, writing) : NULL;
    if (!wq) return -LINUX_EAGAIN;
    uint32_t interest = writing ? GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP
                                : GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR;
    // A file that time changes (a timer's expiry, room in a sound device) says when it next does,
    // which the wait then counts as a wake-up.
    int timer = (how == KERNEL_FILE_READ || how == KERNEL_FILE_WRITE) && resource.ops->next_deadline_ns;
    uint32_t direction = writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
    int64_t deadline = timer ? resource.ops->next_deadline_ns(resource.metadata, direction) : -1;

    KernelTask *task = kernel_current;
    if (kernel_park_may(task)) {
        KernelParkWait *wait = kernel_park_reserve(task, 1);
        if (!wait) return -LINUX_ENOMEM;
        wait->waiter.interest_mask = interest;
        wait->queue = wq;
        kernel_wq_add(wq, &wait->waiter);
        res = attempt(resource, how, buf, len, &nonblock);
        if (res != -LINUX_EAGAIN || nonblock) {
            kernel_park_drop(wait, 1);
            return res;
        }
        return kernel_park_hold(task, 1, 0, NULL, deadline);
    }

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    for (;;) {
        KernelWaiter w = {.blocker = &blocker, .interest_mask = interest};
        kernel_blocker_reset(&blocker);
        kernel_wq_add(wq, &w);
        res = attempt(resource, how, buf, len, &nonblock);
        if (res != -LINUX_EAGAIN || nonblock) {
            kernel_wq_remove(wq, &w);
            break;
        }
        if (timer)
            deadline = resource.ops->next_deadline_ns(resource.metadata, direction);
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

int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks) {
    return kernel_file_transfer(resource, KERNEL_FILE_READ, buf, len, 1, hooks);
}

int64_t kernel_file_write(GuestFdResource resource, const void *buf, size_t len, const KernelBlockHooks *hooks) {
    return kernel_file_transfer(resource, KERNEL_FILE_WRITE, (void *)buf, len, 1, hooks);
}

int64_t kernel_file_transfer(GuestFdResource resource, KernelFileTransfer how, void *buf, size_t len, int wait,
                             const KernelBlockHooks *hooks) {
    const KernelFileOps *ops = resource.ops;
    switch (how) {
    case KERNEL_FILE_WRITE:
        if (ops && ops->no_stream_write) return -LINUX_EINVAL;
        if (!ops || !ops->write) return -LINUX_EBADF;
        break;
    case KERNEL_FILE_PEEK:
    case KERNEL_FILE_ROOM:
        if (!ops || !ops->pipe_peek || !ops->pipe_room) return -LINUX_EINVAL;
        break;
    default:
        if (!ops || !ops->read) return -LINUX_EBADF;
        break;
    }
    if (ops->waits && (how == KERNEL_FILE_READ || how == KERNEL_FILE_WRITE)) {
        // A file that waits in its own operation reads its own flags, and is told by these not to.
        unsigned flags = wait ? 0 : KOPEN_NONBLOCK;
        return how == KERNEL_FILE_WRITE ? ops->write(resource.metadata, buf, len, flags)
                                            : ops->read(resource.metadata, buf, len, flags);
    }
    int nonblock;
    if (!wait) return attempt(resource, how, buf, len, &nonblock);
    return blocking_transfer(resource, how, buf, len, hooks);
}
