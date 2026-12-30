// Pipes whose open ends and bytes survive a fork or a worker handoff.
#include "core/event/shared_pipe.h"
#include "core/linux_errno.h"
#include "core/fd/fasync.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/event/park.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// What a FIFO end's inode is: an anonymous pipe's, a tmpfs node (the instance's fifo_inodes answer
// for it), or a marker file of a host directory (the pipe record keeps what its stat said).
enum { FIFO_ANONYMOUS, FIFO_TMPFS, FIFO_HOST };

typedef struct {
    Instance *instance;
    KernelObjectId id;
    uint32_t end_slot; // 1-based slot in KernelSharedFifos.ends (cached at open/adopt)
    int named; // FIFO_*
    KernelWakeWatch watch;
    GuestFileDescription *wrapper;
} FifoFile;

enum { PIPE_SNAPSHOT_MODE = 1, PIPE_SNAPSHOT_REOPEN = 2, PIPE_SNAPSHOT_ASYNC = 3, PIPE_SNAPSHOT_ASYNC_ID = 4 };

// Locks. The store's lock (lock) guards its slots: which pipes and ends are in use (the slot
// pools, `find_pipe`, `lookup_end_slot`), and the pages reserved. Each pipe's own (pipe_lock) guards
// its queue, its read and write generations, its mode, its list of O_ASYNC ends and its ends'
// records (flags, O_ASYNC). What makes a pipe or an end what it is (inode, device, the slot's
// generation, the counts of readers, writers and opens, an end's pipe and id) changes under both,
// so either lock lets it be read. The store's comes first when both are taken. A read or a write
// takes only its pipe's lock, and the pool's map of pages is atomic (core/event/pipe.c): pipes of
// different processes are used at once, as Linux's are, instead of one at a time across the
// instance (tests/linux/pipe_parallel.c).
static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &instance->fifos->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->fifos->lock); }
static void pipe_lock(Instance *instance, KernelSharedFifo *pipe) { kernel_ptable_lock_word(instance->processes, &pipe->lock); }
static void pipe_unlock(KernelSharedFifo *pipe) { kernel_ptable_unlock_word(&pipe->lock); }

static KernelSharedFifoEnd *end_of(const FifoFile *file) {
    return &file->instance->fifos->ends[file->end_slot - 1u];
}

static KernelSharedFifo *pipe_of(const FifoFile *file) {
    return &file->instance->fifos->pipes[end_of(file)->pipe - 1u];
}

static uint32_t lookup_end_slot(Instance *instance, KernelObjectId id) {
    uint32_t slot = kernel_object_slot(instance->objects, id);
    if (!slot || slot > KERNEL_PIPE_ENDS) return 0;
    const KernelSharedFifoEnd *end = &instance->fifos->ends[slot - 1u];
    return end->pipe && kernel_object_same(end->id, id) ? slot : 0;
}

static KernelObjectId pipe_source(const KernelSharedFifos *store, const KernelSharedFifo *pipe) {
    return (KernelObjectId){.index = (uint32_t)(pipe - store->pipes) + 1, .generation = pipe->generation};
}

static KernelPipeStorage pipe_storage(Instance *instance) {
#ifdef HOST_PIPE_POOL_DYNAMIC
    return (KernelPipeStorage){.chunks = instance->pipe_payloads->chunks, .occupied = instance->fifos->occupied,
                               .pages = KERNEL_PIPE_POOL_PAGES, .committed_bytes = &instance->fifos->committed_bytes,
                               .commit = NULL};
#else
    return (KernelPipeStorage){.bytes = instance->pipe_payloads->bytes, .occupied = instance->fifos->occupied,
                               .pages = KERNEL_PIPE_POOL_PAGES, .committed_bytes = &instance->fifos->committed_bytes,
                               .commit = instance->commit_reserved};
#endif
}

static int reserve_pages(KernelSharedFifos *store, uint32_t old_capacity, uint32_t new_capacity) {
    uint32_t pages = store->reserved_pages - old_capacity / KERNEL_PIPE_BUF + new_capacity / KERNEL_PIPE_BUF;
    if (pages > KERNEL_PIPE_POOL_PAGES) return 0;
    store->reserved_pages = pages;
    return 1;
}

// Mirrors Linux's pipe-user-pages-soft: once the pool passes 75% reserved (or cannot fit the
// default size), newly created pipes shrink to KERNEL_PIPE_MIN_CAPACITY (2 pages) instead of
// failing with ENFILE/ENOMEM, allowing a process to open up to its fd limit (LTP pipe06/pipe07).
static int reserve_pages_new_pipe(KernelSharedFifos *store, uint32_t requested, int allow_shrink,
                                  uint32_t *granted) {
    uint32_t cap = requested;
    if (allow_shrink && cap > KERNEL_PIPE_MIN_CAPACITY) {
        uint32_t soft_limit = (KERNEL_PIPE_POOL_PAGES * 3u) / 4u;
        if (store->reserved_pages + cap / KERNEL_PIPE_BUF > soft_limit) cap = KERNEL_PIPE_MIN_CAPACITY;
    }
    if (reserve_pages(store, 0, cap)) {
        *granted = cap;
        return 1;
    }
    if (allow_shrink && cap > KERNEL_PIPE_MIN_CAPACITY && reserve_pages(store, 0, KERNEL_PIPE_MIN_CAPACITY)) {
        *granted = KERNEL_PIPE_MIN_CAPACITY;
        return 1;
    }
    return 0;
}

static void arm(FifoFile *file) { kernel_wake_arm(file->instance->wake, file->watch.point); }

static void changed(Instance *instance, KernelObjectId source, uint32_t events) {
    kernel_wake_notify(instance->wake, &instance->fifos->changed[source.index - 1], events);
    kernel_wake_notify(instance->wake, &instance->events->changed, events);
}

static void unlink_async_end(KernelSharedFifos *store, KernelSharedFifo *pipe, uint32_t end_slot) {
    KernelSharedFifoEnd *end = &store->ends[end_slot - 1u];
    uint32_t *link = &pipe->async_head;
    while (*link && *link != end_slot) link = &store->ends[*link - 1u].async_next;
    if (*link) *link = end->async_next;
    end->async_next = 0;
}

static void notify_async(Instance *instance, KernelObjectId source, int writing) {
    // Snapshot recipients separately from delivery, which can wake another worker.
    GuestFileAsync inline_recipients[8];
    GuestFileAsync *recipients = inline_recipients;
    size_t count = 0, capacity = sizeof(inline_recipients) / sizeof(*inline_recipients);
    KernelSharedFifos *store = instance->fifos;
    KernelSharedFifo *pipe = &store->pipes[source.index - 1];
    pipe_lock(instance, pipe);
    if (pipe->inode && pipe->generation == source.generation) {
        unsigned excluded = writing ? KOPEN_WRONLY : KOPEN_RDONLY;
        for (uint32_t slot = pipe->async_head; slot; slot = store->ends[slot - 1u].async_next) {
            const KernelSharedFifoEnd *end = &store->ends[slot - 1u];
            if ((end->flags & KOPEN_ACCMODE) == excluded || !end->async.owner ||
                !kernel_object_live(instance->objects, end->id)) continue;
            if (count == capacity) {
                // Grown under the pipe's lock, which the store's slots do not need.
                size_t more = capacity * 2;
                GuestFileAsync *all = recipients == inline_recipients ? malloc(more * sizeof(*all))
                                                                      : realloc(recipients, more * sizeof(*all));
                if (!all) break;
                if (recipients == inline_recipients) memcpy(all, inline_recipients, sizeof(inline_recipients));
                recipients = all;
                capacity = more;
            }
            recipients[count++] = end->async;
        }
    }
    pipe_unlock(pipe);
    int32_t code = writing ? LINUX_POLL_IN : LINUX_POLL_OUT;
    uint32_t band = writing ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM
                            : GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_WRBAND;
    kernel_fasync_notify(instance->processes, recipients, count, code, band);
    if (recipients != inline_recipients) free(recipients);
}

// Under the store's lock.
static KernelObjectId retire_end(Instance *instance, uint32_t end_slot) {
    KernelSharedFifos *store = instance->fifos;
    KernelSharedFifoEnd *end = &store->ends[end_slot - 1u];
    uint32_t pipe_slot = end->pipe;
    KernelSharedFifo *pipe = &store->pipes[pipe_slot - 1u];
    pipe_lock(instance, pipe);
    if (end->async.async) unlink_async_end(store, pipe, end_slot);
    unsigned access = end->flags & KOPEN_ACCMODE;
    int peer_closed = 0;
    if (access != KOPEN_WRONLY && !--pipe->readers) peer_closed = 1;
    if (access != KOPEN_RDONLY && !--pipe->writers) peer_closed = 1;
    *end = (KernelSharedFifoEnd){0};
    KERNEL_SLOT_POOL_FREE(store, end_pool, end_slot);
    ++pipe->read_generation;
    ++pipe->write_generation;
    if (!pipe->readers && !pipe->writers) {
        // Neither old payload bytes nor open counters carry into the next set of opens.
        const KernelPipeStorage storage = {.occupied = store->occupied};
        kernel_pipe_take(&pipe->data, &storage, 0, NULL, pipe->data.used);
        kernel_pipe_trim(&pipe->data, &storage);
        reserve_pages(store, kernel_pipe_data_capacity(&pipe->data), 0);
        pipe->inode = pipe->device = 0;
        pipe->reader_opens = pipe->writer_opens = 0;
        pipe->uid = pipe->gid = 0;
        pipe->anonymous = pipe->mode = 0;
        pipe->data = (KernelPipeData){0};
        KERNEL_SLOT_POOL_FREE(store, pipe_pool, pipe_slot);
    }
    KernelObjectId source = peer_closed && pipe->inode ? pipe_source(store, pipe) : (KernelObjectId){0};
    pipe_unlock(pipe);
    return source;
}

static void notify_peer_closed(Instance *instance, KernelObjectId source) {
    if (!kernel_object_valid(source)) return;
    kernel_shared_epoll_fifo_changed(instance, source, GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_ERR, 1);
    kernel_wake_notify(instance->wake, &instance->fifos->changed[source.index - 1], GUEST_EVENT_HUP | GUEST_EVENT_ERR);
    notify_async(instance, source, 1);
    notify_async(instance, source, 0);
}

void kernel_shared_fifo_reap(Instance *instance) {
    if (!instance || !instance->fifos ||
        !__atomic_load_n(&instance->fifos->end_pool.active, __ATOMIC_ACQUIRE))
        return;
    KernelSharedFifos *store = instance->fifos;
    int notify = 0;
    for (;;) {
        KernelObjectId retired[64];
        size_t count = 0;
        int more = 0;
        lock(instance);
        KERNEL_SLOT_POOL_FOR_EACH(store, end_pool, slot) {
            KernelSharedFifoEnd *end = &store->ends[slot - 1u];
            if (end->pipe && !kernel_object_live(instance->objects, end->id)) {
                if (count == sizeof(retired) / sizeof(*retired)) {
                    more = 1;
                    break;
                }
                KernelObjectId source = retire_end(instance, slot);
                if (kernel_object_valid(source)) retired[count++] = source;
                notify = 1;
            }
        }
        unlock(instance);
        for (size_t i = 0; i < count; ++i) notify_peer_closed(instance, retired[i]);
        if (!more) break;
    }
    if (notify) kernel_wake_notify(instance->wake, &instance->events->changed, GUEST_EVENT_HUP | GUEST_EVENT_ERR);
}

static int64_t file_read(void *object, void *out, size_t size, unsigned flags) {
    (void)flags;
    FifoFile *file = object;
    Instance *instance = file->instance;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    int64_t got = -LINUX_EBADF;
    int wake_writer = 0;
    int notify_writer = 0;
    KernelObjectId source = pipe_source(instance->fifos, pipe);
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_WRONLY) {
        const KernelPipeStorage storage = pipe_storage(instance);
        int was_full = kernel_pipe_data_full(&pipe->data);
        got = size ? kernel_pipe_take(&pipe->data, &storage, pipe->writers != 0, out, size) : 0;
        notify_writer = size && pipe->async_head;
        wake_writer = was_full && !kernel_pipe_data_full(&pipe->data);
        if (wake_writer) ++pipe->write_generation;
        if (got == -LINUX_EAGAIN) arm(file);
    }
    pipe_unlock(pipe);
    if (got > 0) kernel_shared_epoll_fifo_changed(instance, source, wake_writer ? GUEST_EVENT_OUT : 0, 0);
    if (wake_writer) changed(instance, source, GUEST_EVENT_OUT);
    if (notify_writer) notify_async(instance, source, 0);
    return got;
}

static int64_t file_write(void *object, const void *in, size_t size, unsigned flags) {
    (void)flags;
    FifoFile *file = object;
    Instance *instance = file->instance;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    KernelObjectId source = pipe_source(instance->fifos, pipe);
    int64_t put = -LINUX_EBADF;
    int notify_reader = 0;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        const KernelPipeStorage storage = pipe_storage(instance);
        put = kernel_pipe_put(&pipe->data, &storage, pipe->readers != 0, in, size);
        notify_reader = size && pipe->async_head;
        if (put > 0) ++pipe->read_generation;
        if (put == -LINUX_EAGAIN) arm(file);
    }
    pipe_unlock(pipe);
    if (put > 0) {
        kernel_shared_epoll_fifo_changed(instance, source, GUEST_EVENT_IN, 0);
        changed(instance, source, GUEST_EVENT_IN);
    }
    if (put == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    if (notify_reader) notify_async(instance, source, 1);
    return put;
}

static int64_t file_peek(void *object, void *out, size_t size, size_t skip) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    if (!size) return 0;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    int64_t got = -LINUX_EBADF;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_WRONLY) {
        const KernelPipeStorage storage = pipe_storage(instance);
        got = kernel_pipe_peek(&pipe->data, &storage, pipe->writers != 0, out, size, skip);
        if (got == -LINUX_EAGAIN) arm(file);
    }
    pipe_unlock(pipe);
    return got;
}

static int64_t file_drop(void *object, size_t size) { return file_read(object, NULL, size, 0); }

// Both pipes' locks are held at once, the lower slot's first, as Linux's pipe_double_lock holds them by
// address: what is linked is one run of the source, whoever reads or writes either pipe meanwhile. What
// each side tells its waiters, pollers and O_ASYNC owners is a read's (the source, where `move`) and a
// write's (the target).
static int64_t file_link(void *object, void *target, size_t size, int move) {
    FifoFile *file = object, *other = target;
    Instance *instance = file->instance;
    if (other->instance != instance) return -LINUX_EINVAL;
    KernelSharedFifo *source = pipe_of(file), *sink = pipe_of(other);
    if (source == sink) return -LINUX_EINVAL;
    KernelSharedFifo *first = source < sink ? source : sink, *second = source < sink ? sink : source;
    pipe_lock(instance, first);
    pipe_lock(instance, second);
    KernelObjectId from = pipe_source(instance->fifos, source), to = pipe_source(instance->fifos, sink);
    int64_t linked = -LINUX_EBADF;
    int wake_writer = 0, notify_writer = 0, notify_reader = 0;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_WRONLY && (end_of(other)->flags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        const KernelPipeStorage storage = pipe_storage(instance);
        int was_full = kernel_pipe_data_full(&source->data);
        linked = kernel_pipe_link(&source->data, &storage, source->writers != 0, &sink->data, &storage,
                                  sink->readers != 0, size, move);
        if (linked > 0) {
            ++sink->read_generation;
            notify_reader = sink->async_head != 0;
            notify_writer = move && source->async_head;
            wake_writer = move && was_full && !kernel_pipe_data_full(&source->data);
            if (wake_writer) ++source->write_generation;
        }
    }
    pipe_unlock(second);
    pipe_unlock(first);
    if (linked > 0) {
        if (move) kernel_shared_epoll_fifo_changed(instance, from, wake_writer ? GUEST_EVENT_OUT : 0, 0);
        kernel_shared_epoll_fifo_changed(instance, to, GUEST_EVENT_IN, 0);
        changed(instance, to, GUEST_EVENT_IN);
    }
    if (wake_writer) changed(instance, from, GUEST_EVENT_OUT);
    if (notify_writer) notify_async(instance, from, 0);
    if (notify_reader) notify_async(instance, to, 1);
    if (linked == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    return linked;
}

static int64_t file_room(void *object) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    int64_t room = -LINUX_EBADF;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        room = kernel_pipe_room(&pipe->data, pipe->readers != 0);
        if (room == -LINUX_EAGAIN) arm(file);
    }
    pipe_unlock(pipe);
    if (room == -LINUX_EPIPE) kernel_signal_broken_pipe(kernel_current);
    return room;
}

static uint32_t fifo_read_mask(const KernelSharedFifo *pipe, const KernelSharedFifoEnd *end) {
    int saw_writer = end ? (end->had_writer || pipe->writer_opens != end->writer_opens)
                         : (pipe->anonymous || pipe->writer_opens != 0);
    return (pipe->data.used ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0) |
           (!pipe->writers && saw_writer ? GUEST_EVENT_HUP | GUEST_EVENT_RDHUP : 0);
}

static uint32_t fifo_write_mask(const KernelSharedFifo *pipe) {
    return guest_poll_with_normal(kernel_pipe_write_ready(&pipe->data, pipe->readers != 0));
}

static uint32_t fifo_end_mask(const KernelSharedFifo *pipe, const KernelSharedFifoEnd *end, unsigned access) {
    return (access != KOPEN_WRONLY ? fifo_read_mask(pipe, end) : 0) |
           (access != KOPEN_RDONLY ? fifo_write_mask(pipe) : 0);
}

uint32_t kernel_shared_fifo_ready(Instance *instance, KernelObjectId id, uint32_t *read_generation,
                                  uint32_t *write_generation) {
    uint32_t mask = 0;
    lock(instance);
    uint32_t slot = lookup_end_slot(instance, id);
    if (slot) {
        const KernelSharedFifoEnd *end = &instance->fifos->ends[slot - 1u];
        KernelSharedFifo *pipe = &instance->fifos->pipes[end->pipe - 1u];
        pipe_lock(instance, pipe);
        mask = fifo_end_mask(pipe, end, end->flags & KOPEN_ACCMODE);
        *read_generation = pipe->read_generation;
        *write_generation = pipe->write_generation;
        pipe_unlock(pipe);
    }
    unlock(instance);
    return mask;
}

int kernel_shared_fifo_watch_source(Instance *instance, KernelObjectId target, KernelObjectId *source,
                                    unsigned *access, uint32_t *ready) {
    KernelSharedFifos *store = instance->fifos;
    lock(instance);
    uint32_t slot = lookup_end_slot(instance, target);
    if (slot) {
        const KernelSharedFifoEnd *end = &store->ends[slot - 1u];
        KernelSharedFifo *pipe = &store->pipes[end->pipe - 1u];
        pipe_lock(instance, pipe);
        *source = pipe_source(store, pipe);
        *access = end->flags & KOPEN_ACCMODE;
        *ready = fifo_end_mask(pipe, end, *access);
        pipe_unlock(pipe);
    }
    unlock(instance);
    return slot != 0;
}

int kernel_shared_fifo_source_ready(Instance *instance, KernelObjectId source, uint32_t ready[2]) {
    KernelSharedFifo *pipe = &instance->fifos->pipes[source.index - 1];
    pipe_lock(instance, pipe);
    int live = pipe->inode && pipe->generation == source.generation;
    if (live) {
        ready[0] = fifo_read_mask(pipe, NULL);
        ready[1] = fifo_write_mask(pipe);
    }
    pipe_unlock(pipe);
    return live;
}

static uint32_t file_poll(void *object) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    arm(file);
    const KernelSharedFifoEnd *end = end_of(file);
    KernelSharedFifo *pipe = &instance->fifos->pipes[end->pipe - 1u];
    pipe_lock(instance, pipe);
    uint32_t mask = fifo_end_mask(pipe, end, end->flags & KOPEN_ACCMODE);
    pipe_unlock(pipe);
    return mask;
}

static KernelWaiterQueue *file_wait_queue(void *object, int for_write) {
    (void)for_write;
    FifoFile *file = object;
    return &file->watch.queue;
}

static int file_set_flags(void *object, unsigned flags) {
    FifoFile *file = object;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    KernelSharedFifoEnd *end = end_of(file);
    end->flags = (end->flags & ~KERNEL_PIPE_SETFL_FLAGS) | (flags & KERNEL_PIPE_SETFL_FLAGS);
    pipe_unlock(pipe);
    return 0;
}

static int file_get_flags(void *object) {
    FifoFile *file = object;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    int flags = (int)end_of(file)->flags;
    pipe_unlock(pipe);
    return flags;
}

static void file_async_state(void *object, GuestFileAsync *state, unsigned fields) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    KernelSharedFifoEnd *end = end_of(file);
    int was_enabled = end->async.async;
    kernel_fasync_update(&end->async, state, fields);
    if (end->async.async != was_enabled) {
        if (was_enabled) {
            unlink_async_end(instance->fifos, pipe, file->end_slot);
        } else {
            end->async_next = pipe->async_head;
            pipe->async_head = file->end_slot;
        }
    }
    *state = end->async;
    pipe_unlock(pipe);
}

static int64_t file_ioctl(void *object, uint32_t request, void *out) {
    if (request != KERNEL_FIONREAD || !out) return -LINUX_ENOTTY;
    FifoFile *file = object;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    int32_t count = (int32_t)pipe->data.used;
    pipe_unlock(pipe);
    memcpy(out, &count, sizeof(count));
    return 0;
}

static int file_stat(void *object, KernelStat *out) {
    FifoFile *file = object;
    if (file->named == FIFO_TMPFS) return file->instance->fifo_inodes->stat(file->instance, file->id, out);
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    *out = (KernelStat){.dev = pipe->device, .ino = pipe->inode, .mode = 0010000u | pipe->mode, .nlink = 1,
                        .uid = pipe->uid, .gid = pipe->gid,
                        .blksize = 4096};
    pipe_unlock(pipe);
    return 0;
}

static int file_describe(void *object, char *out, size_t size) {
    return kernel_file_inode_name(file_stat, object, out, size);
}

static int file_statfs(void *object, KernelStatfs *out) {
    const FifoFile *file = object;
    if (file->named == FIFO_TMPFS) return file->instance->fifo_inodes->statfs(file->instance, file->id, out);
    kernel_pipefs_stat(out);
    return 0;
}

static int file_chmod(void *object, uint32_t mode) {
    FifoFile *file = object;
    if (file->named == FIFO_TMPFS) return file->instance->fifo_inodes->chmod(file->instance, file->id, mode);
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    pipe->mode = (uint16_t)(mode & 07777u);
    pipe_unlock(pipe);
    return 0;
}

// A pipe's inode is pipefs's, owned by its creator's fsuid and fsgid (KernelSharedFifo.uid, .gid);
// sys_fchown has checked CAP_CHOWN or ownership. A named FIFO's owner is its file system's.
static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    FifoFile *file = object;
    if (file->named == FIFO_TMPFS) return file->instance->fifo_inodes->chown(file->instance, file->id, uid, gid, mode);
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    pipe->uid = uid;
    pipe->gid = gid;
    pipe->mode = (uint16_t)(mode & 07777u);
    pipe_unlock(pipe);
    return 0;
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    FifoFile *file = object;
    return kernel_object_hold(file->instance->objects, file->id, child, undo);
}

static void file_description_created(void *object, GuestFileDescription *wrapper) {
    FifoFile *file = object;
    file->wrapper = wrapper;
    if (file->instance->description_files) guest_description_publish(file->instance->description_files, file->id.index, wrapper);
}

static int file_lock_description(void *object, KernelObjectId *id) {
    const FifoFile *file = object;
    if (id) *id = file->id;
    return 1;
}

static void file_close(void *object) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    kernel_wake_unwatch(instance->wake, &file->watch);
    guest_description_put(instance->description_files, instance->objects, file->id, file->wrapper);
    kernel_shared_fifo_reap(instance);
    if (!kernel_object_live(instance->objects, file->id)) kernel_instance_file_locks_reap(instance, 0);
    free(file);
}

static int64_t file_capacity(void *object, uint32_t size) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    if (size > KERNEL_PIPE_MAX_CAPACITY) return -LINUX_EPERM;
    // Asked with size 0 by every read and write (guest_stream_limit): the pipe's own lock is enough
    // to look. A new size also changes the pages reserved, which are the store's.
    if (size) lock(instance);
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(instance, pipe);
    KernelObjectId source = pipe_source(instance->fifos, pipe);
    uint32_t capacity = kernel_pipe_data_capacity(&pipe->data);
    int error = 0;
    // Partially read buffers still occupy a slot, including when their bytes would fit.
    if (size && size != capacity && pipe->data.count > size / KERNEL_PIPE_BUF) error = -LINUX_EBUSY;
    else if (size && size != capacity && !reserve_pages(instance->fifos, capacity, size)) error = -LINUX_EPERM;
    else if (size && size != capacity) {
        const KernelPipeStorage storage = {.occupied = instance->fifos->occupied};
        kernel_pipe_trim(&pipe->data, &storage);
        capacity = pipe->data.capacity = size;
    }
    // A successful resize is a writer wake even when the capacity stays the same.
    if (size && !error) ++pipe->write_generation;
    pipe_unlock(pipe);
    if (size) unlock(instance);
    if (error) return error;
    if (size) {
        kernel_shared_epoll_fifo_changed(instance, source, GUEST_EVENT_OUT, 0);
        changed(instance, source, GUEST_EVENT_OUT);
    }
    return capacity;
}

static int file_snapshot(void *object, SnapshotWriter *out) {
    FifoFile *file = object;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    if (!pipe->anonymous) {
        pipe_unlock(pipe);
        return -LINUX_EOPNOTSUPP;
    }
    const KernelSharedFifoEnd *end = end_of(file);
    unsigned flags = end->flags;
    uint16_t count = (flags & KOPEN_ACCMODE) == KOPEN_WRONLY ? 0 : pipe->data.count;
    const GuestFileAsync *async = &end->async;
    int has_async = kernel_fasync_set_up(async);
    unsigned version = has_async ? PIPE_SNAPSHOT_ASYNC_ID : PIPE_SNAPSHOT_REOPEN;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_PIPE, version));
    snapshot_put_u64(out, pipe->inode);
    snapshot_put_u32(out, flags);
    snapshot_put_u32(out, kernel_pipe_data_capacity(&pipe->data));
    snapshot_put_u32(out, pipe->uid);
    snapshot_put_u32(out, pipe->gid);
    snapshot_put_u16(out, pipe->mode);
    if (has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        kernel_fasync_encode(async, record);
        snapshot_put_bytes(out, record, sizeof(record));
    }
    snapshot_put_u16(out, count);
    KernelPipeStorage storage = pipe_storage(file->instance);
    for (unsigned i = 0; i < count; ++i) {
        const KernelPipeBuffer *buffer = &pipe->data.buffers[(pipe->data.first + i) % KERNEL_PIPE_PAGES];
        snapshot_put_u16(out, buffer->begin);
        snapshot_put_u16(out, buffer->end);
        snapshot_put_bytes(out, kernel_pipe_page_ptr(&storage, buffer->page) + buffer->begin,
                           buffer->end - buffer->begin);
    }
    pipe_unlock(pipe);
    return out->error;
}

static int reopen_pipe(void *object, uint64_t flags, GuestFdResource *out);

static const KernelFileOps fifo_ops = {
    // Under the pipe's own lock: threads of a process use one end at once.
    .scope = KSCOPE_INSTANCE, .concurrent = 1, .description_created = file_description_created,
    .fork_prepare = file_fork_prepare, .read = file_read, .write = file_write,
    .pipe_peek = file_peek, .pipe_drop = file_drop, .pipe_link = file_link, .pipe_room = file_room,
    .ioctl = file_ioctl, .poll_mask = file_poll, .wait_queue = file_wait_queue, .set_flags = file_set_flags,
    .get_flags = file_get_flags, .stat = file_stat, .statfs = file_statfs, .chmod = file_chmod, .chown = file_chown,
    .describe = file_describe, .close = file_close,
    .pipe_capacity = file_capacity, .snapshot = file_snapshot, .reopen = reopen_pipe,
    .async_state = file_async_state, .lock_description = file_lock_description,
};

int kernel_shared_fifo_file_id(const GuestFdResource *resource, KernelObjectId *id) {
    if (!resource || resource->ops != &fifo_ops) return 0;
    *id = ((const FifoFile *)resource->metadata)->id;
    return 1;
}

static GuestFdResource bind_file(FifoFile *file, Instance *instance, KernelObjectId id, uint32_t end_slot, int named) {
    file->instance = instance;
    file->id = id;
    file->end_slot = end_slot;
    file->named = named;
    // Holding the description keeps its pipe slot stable across fork and adoption.
    kernel_wake_watch(instance->wake, &file->watch, &instance->fifos->changed[end_of(file)->pipe - 1]);
    return (GuestFdResource){.metadata = file, .ops = &fifo_ops, .kind = GUEST_FILE_KERNEL};
}

int kernel_shared_fifo_adopt(Instance *instance, KernelObjectId id, GuestFdResource *out) {
    KernelObjectKey key;
    if (!instance || !instance->fifos || kernel_object_key(instance->objects, id, &key) ||
        !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    int named = key.kind == KERNEL_OBJECT_TMPFS_FIFO_END ? FIFO_TMPFS
                : key.kind == KERNEL_OBJECT_HOST_FIFO_END ? FIFO_HOST : FIFO_ANONYMOUS;
    if (named == FIFO_TMPFS ? !instance->fifo_inodes : named == FIFO_ANONYMOUS && key.kind != KERNEL_OBJECT_FIFO_END)
        return -LINUX_ESTALE;
    lock(instance);
    uint32_t end_slot = lookup_end_slot(instance, id);
    unlock(instance);
    if (!end_slot) return -LINUX_ESTALE;
    FifoFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *out = bind_file(file, instance, id, end_slot, named);
    return 0;
}

static uint32_t find_pipe(KernelSharedFifos *store, uint64_t device, uint64_t inode) {
    if (inode) {
        KERNEL_SLOT_POOL_FOR_EACH(store, pipe_pool, slot) {
            KernelSharedFifo *pipe = &store->pipes[slot - 1u];
            if (!pipe->anonymous && pipe->inode == inode && pipe->device == device) return slot;
        }
    }
    return KERNEL_SLOT_POOL_ALLOC(store, pipe_pool, KERNEL_INSTANCE_FIFOS);
}

static uint32_t install_end(Instance *instance, KernelObjectId id, uint32_t pipe_slot, unsigned flags) {
    KernelSharedFifos *store = instance->fifos;
    uint32_t end_slot = KERNEL_SLOT_POOL_ALLOC(store, end_pool, KERNEL_PIPE_ENDS);
    if (!end_slot) return 0;
    store->ends[end_slot - 1u] = (KernelSharedFifoEnd){.id = id, .pipe = pipe_slot, .flags = flags, .had_writer = 1};
    kernel_object_set_slot(instance->objects, id, end_slot);
    return end_slot;
}

static int reopen_pipe(void *object, uint64_t flags, GuestFdResource *out) {
    if (flags & KOPEN_PATH) return -LINUX_ENOSYS;
    FifoFile *source = object;
    Instance *instance = source->instance;
    // The caller keeps the source description alive. Its queue and kind stay fixed.
    KernelSharedFifo *source_pipe = pipe_of(source);
    pipe_lock(instance, source_pipe);
    int anonymous = source_pipe->anonymous;
    pipe_unlock(source_pipe);
    if (!anonymous) return -LINUX_ENOSYS;
    if (flags & KOPEN_NOFOLLOW) return -LINUX_ELOOP;
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    unsigned access = (unsigned)flags & KOPEN_ACCMODE;
    if (access == KOPEN_ACCMODE) return -LINUX_EINVAL;
    FifoFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_FIFO_END};
    KernelObjectId id;
    int error = kernel_object_get(instance->objects, &key, &id);
    if (error) {
        free(file);
        return error;
    }
    KernelSharedFifos *store = instance->fifos;
    uint32_t end_slot = 0, wake = 0;
    KernelObjectId queue = {0};
    for (int attempt = 0; attempt < 2; ++attempt) {
        error = 0;
        lock(instance);
        KernelSharedFifo *pipe = pipe_of(source);
        end_slot = install_end(instance, id, end_of(source)->pipe,
                               access | ((unsigned)flags & KERNEL_PIPE_SETFL_FLAGS));
        if (end_slot) {
            pipe_lock(instance, pipe);
            // An anonymous pipe can be reopened without rendezvousing with a peer.
            if (access != KOPEN_WRONLY) {
                ++pipe->reader_opens;
                if (pipe->readers++ == 0) {
                    ++pipe->write_generation;
                    wake |= GUEST_EVENT_OUT;
                }
            }
            if (access != KOPEN_RDONLY) {
                ++pipe->writer_opens;
                if (pipe->writers++ == 0) {
                    ++pipe->read_generation;
                    wake |= GUEST_EVENT_IN;
                }
            }
            queue = pipe_source(store, pipe);
            pipe_unlock(pipe);
        } else {
            error = -LINUX_ENFILE;
        }
        unlock(instance);
        if (error != -LINUX_ENFILE || attempt) break;
        kernel_shared_fifo_reap(instance);
    }
    if (error) {
        kernel_object_put(instance->objects, id);
        free(file);
        return error;
    }
    *out = bind_file(file, instance, id, end_slot, 0);
    if (wake) {
        kernel_shared_epoll_fifo_changed(instance, queue, wake, 1);
        changed(instance, queue, wake);
    }
    return 0;
}

static int create_pipe_pair(Instance *instance, uint32_t capacity, int allow_shrink, unsigned flags, uint32_t uid,
                            uint32_t gid, GuestFdResource ends[2]) {
    if (capacity < KERNEL_PIPE_BUF || capacity > KERNEL_PIPE_MAX_CAPACITY ||
        (capacity & (capacity - 1)))
        return -LINUX_EINVAL;
    FifoFile *read_end = calloc(1, sizeof(*read_end)), *write_end = calloc(1, sizeof(*write_end));
    if (!read_end || !write_end) {
        free(read_end);
        free(write_end);
        return -LINUX_ENOMEM;
    }
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_FIFO_END};
    KernelObjectId reader = {0}, writer = {0};
    int error = kernel_object_get(instance->objects, &key, &reader);
    if (!error) error = kernel_object_get(instance->objects, &key, &writer);
    KernelSharedFifos *store = instance->fifos;
    uint32_t read_slot = 0, write_slot = 0;
    if (!error) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            error = 0;
            read_slot = write_slot = 0;
            lock(instance);
            uint32_t index = find_pipe(store, 0, 0);
            uint32_t granted = 0;
            if (index && reserve_pages_new_pipe(store, capacity, allow_shrink, &granted)) {
                read_slot = install_end(instance, reader, index, KOPEN_RDONLY | flags);
                write_slot = read_slot ? install_end(instance, writer, index, KOPEN_WRONLY | flags) : 0;
                if (read_slot && write_slot) {
                    KernelSharedFifo *pipe = &store->pipes[index - 1u];
                    pipe_lock(instance, pipe); // a stale source of the slot's last pipe may look
                    ++pipe->generation;
                    pipe->inode = ++store->anonymous_inode;
                    pipe->anonymous = 1;
                    pipe->mode = KERNEL_PIPE_DEFAULT_MODE;
                    pipe->uid = uid;
                    pipe->gid = gid;
                    pipe->data.capacity = granted;
                    pipe->readers = pipe->writers = 1;
                    pipe_unlock(pipe);
                } else {
                    if (read_slot) {
                        store->ends[read_slot - 1u] = (KernelSharedFifoEnd){0};
                        KERNEL_SLOT_POOL_FREE(store, end_pool, read_slot);
                        kernel_object_set_slot(instance->objects, reader, 0);
                    }
                    reserve_pages(store, granted, 0);
                    KERNEL_SLOT_POOL_FREE(store, pipe_pool, index);
                    error = -LINUX_ENFILE;
                }
            } else {
                if (index) KERNEL_SLOT_POOL_FREE(store, pipe_pool, index);
                error = -LINUX_ENFILE;
            }
            unlock(instance);
            if (error != -LINUX_ENFILE || attempt) break;
            kernel_shared_fifo_reap(instance);
        }
    }
    if (error) {
        if (kernel_object_valid(reader)) kernel_object_put(instance->objects, reader);
        if (kernel_object_valid(writer)) kernel_object_put(instance->objects, writer);
        free(read_end);
        free(write_end);
        return error;
    }
    ends[0] = bind_file(read_end, instance, reader, read_slot, 0);
    ends[1] = bind_file(write_end, instance, writer, write_slot, 0);
    return 0;
}

int kernel_shared_pipe_pair(Instance *instance, uint32_t capacity, unsigned flags, uint32_t uid, uint32_t gid,
                            GuestFdResource ends[2]) {
    return create_pipe_pair(instance, capacity, 0, flags, uid, gid, ends);
}

typedef struct {
    GuestFdResource ends[2];
    int taken[2];
    const void *slots;
    size_t slots_size;
} RestoredSharedPipe;

static void restored_pipe_release(void *object) {
    RestoredSharedPipe *pipe = object;
    for (int end = 0; end < 2; ++end)
        if (!pipe->taken[end]) guest_resource_close(pipe->ends[end]);
    free(pipe);
}

static int restore_buffers(FifoFile *reader, uint16_t count, SnapshotReader *in) {
    Instance *instance = reader->instance;
    KernelSharedFifo *pipe = pipe_of(reader);
    pipe_lock(instance, pipe);
    const KernelPipeStorage storage = pipe_storage(instance);
    int error = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint16_t begin = snapshot_get_u16(in), end = snapshot_get_u16(in);
        if (begin >= end || end > KERNEL_PIPE_BUF) {
            error = -LINUX_EINVAL;
            break;
        }
        const void *bytes = snapshot_get_view(in, end - begin);
        error = bytes ? kernel_pipe_append_buffer(&pipe->data, &storage, begin, end, bytes) : -LINUX_EINVAL;
        if (error) break;
    }
    pipe_unlock(pipe);
    return error;
}

typedef struct {
    uint64_t key;
    uint32_t flags, capacity, uid, gid;
    uint16_t mode;
    GuestFileAsync async;
} SharedPipeRecord;

static int read_pipe_record(SnapshotReader *in, uint32_t version, SharedPipeRecord *record) {
    *record = (SharedPipeRecord){.key = snapshot_get_u64(in)};
    record->flags = snapshot_get_u32(in);
    record->capacity = snapshot_get_u32(in);
    record->uid = snapshot_get_u32(in);
    record->gid = snapshot_get_u32(in);
    record->mode = version >= PIPE_SNAPSHOT_MODE ? snapshot_get_u16(in) : KERNEL_PIPE_DEFAULT_MODE;
    if (version >= PIPE_SNAPSHOT_ASYNC) {
        int identity = version >= PIPE_SNAPSHOT_ASYNC_ID;
        uint8_t bytes[KERNEL_FASYNC_RECORD];
        snapshot_get_bytes(in, bytes, identity ? KERNEL_FASYNC_RECORD : KERNEL_FASYNC_RECORD_OLD);
        int error = in->error ? in->error : kernel_fasync_decode(bytes, identity, &record->async);
        if (error) return error;
    }
    return in->error;
}

static int shared_pipe_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                               GuestFdResource *out) {
    SharedPipeRecord record;
    if (read_pipe_record(in, version, &record)) return -LINUX_EINVAL;
    uint64_t key = record.key;
    uint32_t flags = record.flags, capacity = record.capacity, uid = record.uid, gid = record.gid;
    uint16_t mode = record.mode;
    size_t slots_start = in->position;
    uint16_t count = snapshot_get_u16(in);
    unsigned access = flags & KOPEN_ACCMODE;
    int writer = access == KOPEN_WRONLY;
    // Host pipes use keys with the top bit set.
    if (in->error || !key || key >> 63 || mode > 07777u || flags & ~(KOPEN_ACCMODE | KERNEL_PIPE_SETFL_FLAGS) ||
        access == KOPEN_ACCMODE || (access == KOPEN_RDWR && version < PIPE_SNAPSHOT_REOPEN) ||
        (writer && count) || count > capacity / KERNEL_PIPE_BUF)
        return -LINUX_EINVAL;

    RestoredSharedPipe *pipe = kernel_snapshot_object(restore, key);
    if (!pipe && restore->session && !restore->shared_objects) {
        // Multi-host-process session restore: check if another host worker of this session
        // already created the anonymous pipe with `inode == key` in KernelInstanceShared.fifos.
        Instance *instance = restore->process->instance;
        if (instance && instance->fifos) {
            KernelSharedFifos *store = instance->fifos;
            uint32_t found_slot = 0;
            lock(instance);
            KERNEL_SLOT_POOL_FOR_EACH(store, pipe_pool, s) {
                KernelSharedFifo *candidate = &store->pipes[s - 1u];
                if ((candidate->readers || candidate->writers) &&
                    candidate->anonymous && candidate->inode == key) {
                    found_slot = s;
                    break;
                }
            }
            unlock(instance);
            if (found_slot) {
                FifoFile *file = calloc(1, sizeof(*file));
                if (!file) return -LINUX_ENOMEM;
                const KernelObjectKey okey = {.kind = KERNEL_OBJECT_FIFO_END};
                KernelObjectId id;
                int err = kernel_object_get(instance->objects, &okey, &id);
                if (err) {
                    free(file);
                    return err;
                }
                lock(instance);
                KernelSharedFifo *existing = &store->pipes[found_slot - 1u];
                uint32_t end_slot = install_end(instance, id, found_slot, access | (flags & KERNEL_PIPE_SETFL_FLAGS));
                if (end_slot) {
                    pipe_lock(instance, existing);
                    if (access != KOPEN_WRONLY) {
                        ++existing->reader_opens;
                        existing->readers++;
                    }
                    if (access != KOPEN_RDONLY) {
                        ++existing->writer_opens;
                        existing->writers++;
                    }
                    pipe_unlock(existing);
                } else {
                    err = -LINUX_ENFILE;
                }
                unlock(instance);
                if (err) {
                    kernel_object_put(instance->objects, id);
                    free(file);
                    return err;
                }
                *out = bind_file(file, instance, id, end_slot, 0);
                if (!writer && count) {
                    pipe_lock(instance, existing);
                    int empty = existing->data.count == 0;
                    pipe_unlock(existing);
                    if (empty) {
                        err = restore_buffers(file, count, in);
                        if (err) {
                            guest_resource_close(*out);
                            return err;
                        }
                    }
                }
                return 0;
            }
        }
    }
    if (!pipe) {
        Instance *instance = restore->process->instance;
        if (!instance || !instance->fifos) return -LINUX_EOPNOTSUPP;
        pipe = calloc(1, sizeof(*pipe));
        if (!pipe) return -LINUX_ENOMEM;
        int error = kernel_shared_pipe_pair(instance, capacity, 0, uid, gid, pipe->ends);
        if (!error) error = kernel_snapshot_keep(restore, key, pipe, restored_pipe_release);
        if (error) {
            restored_pipe_release(pipe);
            return error;
        }
        if (restore->session) {
            FifoFile *f0 = pipe->ends[0].metadata;
            lock(instance); // the inode is the pipe's identity: under both locks
            KernelSharedFifo *queue = pipe_of(f0);
            pipe_lock(instance, queue);
            queue->inode = key;
            pipe_unlock(queue);
            unlock(instance);
        }
        file_chmod(pipe->ends[0].metadata, mode);
    } else {
        const FifoFile *reader = pipe->ends[0].metadata;
        KernelSharedFifo *queue = pipe_of(reader);
        pipe_lock(reader->instance, queue);
        int matches = capacity == kernel_pipe_data_capacity(&queue->data) && uid == queue->uid &&
                      gid == queue->gid && mode == queue->mode;
        pipe_unlock(queue);
        if (!matches) return -LINUX_EINVAL;
    }
    if (!writer) {
        const void *slots = in->data + slots_start;
        size_t slots_size = in->size - slots_start;
        if (pipe->slots) {
            if (pipe->slots_size != slots_size || memcmp(pipe->slots, slots, slots_size)) return -LINUX_EINVAL;
        } else {
            int error = restore_buffers(pipe->ends[0].metadata, count, in);
            if (error) return error;
            pipe->slots = slots;
            pipe->slots_size = slots_size;
        }
    }
    if (access == KOPEN_RDWR || pipe->taken[writer]) return reopen_pipe(pipe->ends[0].metadata, flags, out);
    file_set_flags(pipe->ends[writer].metadata, flags);
    pipe->taken[writer] = 1;
    *out = pipe->ends[writer];
    return 0;
}

static int shared_pipe_link(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int fd) {
    if (version < PIPE_SNAPSHOT_ASYNC) return 0;
    SharedPipeRecord record;
    if (read_pipe_record(in, version, &record)) return -LINUX_EINVAL;
    // A placeholder end for a peer absent from the snapshot must not synthesize SIGIO.
    kernel_snapshot_drop(restore, record.key);
    const GuestFdResource *resource = guest_fd_get(restore->files->table, fd);
    if (!resource || resource->ops != &fifo_ops) return -LINUX_EINVAL;
    KernelProcessTable *table = restore->process->instance->processes;
    kernel_fasync_restore_owner(table, &record.async, version < PIPE_SNAPSHOT_ASYNC_ID);
    file_async_state(resource->metadata, &record.async, GUEST_ASYNC_OWNER | GUEST_ASYNC_SIGNAL | GUEST_ASYNC_ENABLE);
    return 0;
}

const KernelSnapshotFileKind kernel_shared_pipe_snapshot_kind = {
    KERNEL_SNAPSHOT_FILE_PIPE, PIPE_SNAPSHOT_ASYNC_ID, shared_pipe_restore, shared_pipe_link,
};

int kernel_shared_pipe_create(Instance *instance, GuestFdTable *files, uint64_t flags, uint32_t uid, uint32_t gid,
                              int fds[2]) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    unsigned fd_flags = (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    GuestFdResource ends[2];
    int error = create_pipe_pair(instance, KERNEL_PIPE_CAP, 1, (unsigned)(flags & KOPEN_NONBLOCK), uid, gid, ends);
    if (error) return error;
    int reader = guest_fd_add(files, ends[0], fd_flags);
    if (reader < 0) {
        guest_resource_close(ends[1]);
        return reader;
    }
    int writer = guest_fd_add(files, ends[1], fd_flags);
    if (writer < 0) {
        guest_fd_close(files, reader);
        return writer;
    }
    fds[0] = reader;
    fds[1] = writer;
    return 0;
}

static int wait_partner(FifoFile *file, unsigned access, uint64_t peers, const KernelBlockHooks *block) {
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker};
    KernelWaiterQueue *queue = &file->watch.queue;
    int result = 0;
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wq_add(queue, &waiter);
        arm(file);
        KernelSharedFifo *pipe = pipe_of(file);
        pipe_lock(file->instance, pipe);
        int partnered = access == KOPEN_RDONLY ? pipe->writers || pipe->writer_opens != peers :
                                                 pipe->readers || pipe->reader_opens != peers;
        pipe_unlock(pipe);
        if (!partnered) {
            if (block && block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
            result = kernel_blocker_wait_interruptible(&blocker, -1);
            if (block && block->lock_after_sleep) block->lock_after_sleep(block->ctx);
        }
        kernel_wq_remove(queue, &waiter);
        if (partnered || result) break;
    }
    kernel_blocker_destroy(&blocker);
    return result;
}

// A blocking open that waits for the other end where the call may park (core/event/park.h): the
// end it opened stays open, the call's, with the count of the other side's opens it waits to
// change; the run again takes both back (reclaim_parked). park_partner owns `file` whatever it
// returns: 0 leaves it open for the caller, KERNEL_PARK with the park, and an error has closed it
// (kernel_park_hold's EINTR for a signal that came during the open, before it could park).
static void close_parked(void *file) {
    guest_resource_close((GuestFdResource){.metadata = file, .ops = &fifo_ops, .kind = GUEST_FILE_KERNEL});
}

static int park_partner(KernelTask *task, FifoFile *file, unsigned access, uint64_t peers) {
    int error = kernel_park_keep(task, file, close_parked, &fifo_ops);
    if (error) return error;
    KernelParkWait *wait = kernel_park_reserve(task, 1);
    if (!wait) {
        close_parked(kernel_park_reclaim(task, &fifo_ops));
        return -LINUX_ENOMEM;
    }
    wait->queue = &file->watch.queue;
    kernel_wq_add(wait->queue, &wait->waiter);
    arm(file);
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    int partnered = access == KOPEN_RDONLY ? pipe->writers || pipe->writer_opens != peers :
                                             pipe->readers || pipe->reader_opens != peers;
    pipe_unlock(pipe);
    int64_t parked = partnered ? 0 : kernel_park_hold(task, 1, 0, NULL, -1);
    if (parked == KERNEL_PARK) {
        kernel_park_progress(task, (int64_t)peers + 1);
        return KERNEL_PARK;
    }
    if (!parked) kernel_park_drop(wait, 1);
    kernel_park_reclaim(task, &fifo_ops);
    if (parked) close_parked(file);
    return (int)parked;
}

// The end a parked open of the FIFO at (device, inode) kept, taken back; NULL if there is none.
static FifoFile *reclaim_parked(KernelTask *task, uint64_t device, uint64_t inode) {
    FifoFile *file = kernel_park_may(task) ? kernel_park_reclaim(task, &fifo_ops) : NULL;
    if (!file) return NULL;
    KernelSharedFifo *pipe = pipe_of(file);
    pipe_lock(file->instance, pipe);
    int same = pipe->device == device && pipe->inode == inode;
    pipe_unlock(pipe);
    if (same) return file;
    close_parked(file); // the path names another FIFO now
    return NULL;
}

static int open_named(Instance *instance, KernelObjectId id, uint64_t device, uint64_t inode, int named,
                      const KernelStat *marker, unsigned flags, const KernelBlockHooks *block, GuestFdResource *out) {
    unsigned access = flags & KOPEN_ACCMODE;
    KernelTask *task = kernel_current;
    FifoFile *again = access == KOPEN_ACCMODE ? NULL : reclaim_parked(task, device, inode);
    if (again) {
        // The open parked: its end is open; it waits on for the other side.
        kernel_object_put(instance->objects, id);
        uint64_t peers = (uint64_t)kernel_park_redo(task) - 1;
        int error = park_partner(task, again, access, peers);
        if (!error) *out = (GuestFdResource){.metadata = again, .ops = &fifo_ops, .kind = GUEST_FILE_KERNEL};
        return error;
    }
    FifoFile *file = access == KOPEN_ACCMODE ? NULL : calloc(1, sizeof(*file));
    if (!file) {
        kernel_object_put(instance->objects, id);
        return access == KOPEN_ACCMODE ? -LINUX_EINVAL : -LINUX_ENOMEM;
    }
    int error = 0;
    KernelSharedFifos *store = instance->fifos;
    uint32_t wake = 0, end_slot = 0;
    KernelObjectId queue = {0};
    int partnered = 0;
    uint64_t peers = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        error = 0;
        wake = 0;
        end_slot = 0;
        queue = (KernelObjectId){0};
        partnered = 0;
        peers = 0;
        lock(instance);
        uint32_t index = find_pipe(store, device, inode);
        KernelSharedFifo *pipe = index ? &store->pipes[index - 1u] : NULL;
        if (pipe) pipe_lock(instance, pipe);
        int fresh_pipe = pipe && !pipe->inode;
        uint32_t granted = 0;
        if (!pipe) error = -LINUX_ENFILE;
        else if (access == KOPEN_WRONLY && (flags & KOPEN_NONBLOCK) && !pipe->readers) error = -LINUX_ENXIO;
        else if (fresh_pipe && !reserve_pages_new_pipe(store, KERNEL_PIPE_CAP, 1, &granted)) error = -LINUX_ENFILE;
        else if (!(end_slot = install_end(instance, id, index, access | KOPEN_LARGEFILE | (flags & KERNEL_PIPE_SETFL_FLAGS)))) {
            if (fresh_pipe) reserve_pages(store, granted, 0);
            error = -LINUX_ENFILE;
        } else {
            if (fresh_pipe) {
                ++pipe->generation;
                pipe->data.capacity = granted;
            }
            pipe->device = device;
            pipe->inode = inode;
            if (marker) {
                // A host directory's FIFO: its owner and mode as the marker file says them now.
                pipe->uid = marker->uid;
                pipe->gid = marker->gid;
                pipe->mode = (uint16_t)(marker->mode & 07777u);
            }
            peers = access == KOPEN_RDONLY ? pipe->writer_opens : pipe->reader_opens;
            partnered = access == KOPEN_RDONLY ? pipe->writers != 0 : pipe->readers != 0;
            KernelSharedFifoEnd *end = &store->ends[end_slot - 1u];
            end->writer_opens = pipe->writer_opens;
            end->had_writer = (uint8_t)(access != KOPEN_RDONLY || pipe->writers != 0);
            if (access != KOPEN_WRONLY) {
                if (!pipe->readers++) wake |= GUEST_EVENT_OUT;
                ++pipe->reader_opens;
                ++pipe->write_generation;
            }
            if (access != KOPEN_RDONLY) {
                if (!pipe->writers++) wake |= GUEST_EVENT_IN;
                ++pipe->writer_opens;
                ++pipe->read_generation;
            }
            queue = pipe_source(store, pipe);
        }
        if (pipe) pipe_unlock(pipe);
        if (error && fresh_pipe) KERNEL_SLOT_POOL_FREE(store, pipe_pool, index);
        unlock(instance);
        if (error != -LINUX_ENFILE || attempt) break;
        kernel_shared_fifo_reap(instance);
    }
    if (error) {
        kernel_object_put(instance->objects, id);
        free(file);
        return error;
    }
    GuestFdResource resource = bind_file(file, instance, id, end_slot, named);
    if (wake) kernel_shared_epoll_fifo_changed(instance, queue, wake, 1);
    changed(instance, queue, GUEST_EVENT_IN | GUEST_EVENT_OUT);
    int waits = !partnered && access != KOPEN_RDWR && !(flags & KOPEN_NONBLOCK);
    if (waits && kernel_park_may(task)) {
        // The end is park_partner's from here: the park holds it, or it is closed there on an error
        // (a signal that came before the park, as the reclaimed open's run again needs it).
        error = park_partner(task, file, access, peers);
        if (!error) *out = resource;
        return error;
    }
    if (waits) error = wait_partner(file, access, peers, block);
    if (error) guest_resource_close(resource);
    else *out = resource;
    return error;
}

int kernel_shared_fifo_open(Instance *instance, KernelObjectId id, uint64_t device, uint64_t inode, unsigned flags,
                            const KernelBlockHooks *block, GuestFdResource *out) {
    return open_named(instance, id, device, inode, FIFO_TMPFS, NULL, flags, block, out);
}

int kernel_host_fifo_open(Instance *instance, const KernelStat *marker, unsigned flags, const KernelBlockHooks *block,
                          GuestFdResource *out) {
    if (!instance || !instance->fifos) return -LINUX_ENXIO;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_HOST_FIFO_END};
    KernelObjectId id;
    int error = kernel_object_get(instance->objects, &key, &id);
    if (error) return error;
    return open_named(instance, id, marker->dev, marker->ino, FIFO_HOST, marker, flags, block, out);
}
