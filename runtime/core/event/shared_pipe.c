// Named pipes whose open ends and bytes survive a fork or a worker handoff.
#include "core/event/shared_pipe.h"
#include "core/errno_map.h"
#include "core/instance/instance.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    Instance *instance;
    KernelObjectId id;
    KernelWakeWatch watch;
    GuestFileDescription *wrapper;
} FifoFile;

static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &instance->fifos->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->fifos->lock); }

static KernelSharedFifoEnd *end_of(const FifoFile *file) { return &file->instance->fifos->ends[file->id.index]; }

static KernelSharedFifo *pipe_of(const FifoFile *file) {
    return &file->instance->fifos->pipes[end_of(file)->pipe - 1];
}

static void arm(Instance *instance) { kernel_wake_arm(instance->wake, &instance->fifos->changed); }

static void changed(Instance *instance, uint32_t events) {
    kernel_wake_notify(instance->wake, &instance->fifos->changed, events);
    kernel_wake_notify(instance->wake, &instance->events->changed, events);
}

static void retire_end(KernelSharedFifos *store, KernelSharedFifoEnd *end) {
    KernelSharedFifo *pipe = &store->pipes[end->pipe - 1];
    unsigned access = end->flags & KOPEN_ACCMODE;
    if (access != KOPEN_WRONLY) --pipe->readers;
    if (access != KOPEN_RDONLY) --pipe->writers;
    *end = (KernelSharedFifoEnd){0};
    ++pipe->read_generation;
    ++pipe->write_generation;
    if (!pipe->readers && !pipe->writers) {
        // Neither old payload bytes nor open counters carry into the next set of opens.
        pipe->inode = 0;
        pipe->data.head = pipe->data.used = 0;
    }
}

void kernel_shared_fifo_reap(Instance *instance) {
    if (!instance || !instance->fifos) return;
    KernelSharedFifos *store = instance->fifos;
    int notify = 0;
    lock(instance);
    for (uint32_t i = 1; i < store->ends_used; ++i) {
        KernelSharedFifoEnd *end = &store->ends[i];
        if (end->pipe && !kernel_object_live(instance->objects, end->id)) {
            retire_end(store, end);
            notify = 1;
        }
    }
    unlock(instance);
    if (notify) changed(instance, GUEST_EVENT_HUP | GUEST_EVENT_ERR);
}

static int64_t file_read(void *object, void *out, size_t size, unsigned flags) {
    (void)flags;
    FifoFile *file = object;
    Instance *instance = file->instance;
    lock(instance);
    KernelSharedFifo *pipe = pipe_of(file);
    int64_t got = -LINUX_EBADF;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_WRONLY) {
        got = size ? kernel_pipe_take(&pipe->data, pipe->writers != 0, out, size) : 0;
        if (got > 0) ++pipe->write_generation;
        if (got == -LINUX_EAGAIN) arm(instance);
    }
    unlock(instance);
    if (got > 0) changed(instance, GUEST_EVENT_OUT);
    return got;
}

static int64_t file_write(void *object, const void *in, size_t size, unsigned flags) {
    (void)flags;
    FifoFile *file = object;
    Instance *instance = file->instance;
    lock(instance);
    KernelSharedFifo *pipe = pipe_of(file);
    int64_t put = -LINUX_EBADF;
    if ((end_of(file)->flags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        put = kernel_pipe_put(&pipe->data, pipe->readers != 0, in, size);
        if (put > 0) ++pipe->read_generation;
        if (put == -LINUX_EAGAIN) arm(instance);
    }
    unlock(instance);
    if (put > 0) changed(instance, GUEST_EVENT_IN);
    return put;
}

uint32_t kernel_shared_fifo_ready(Instance *instance, KernelObjectId id, uint32_t *read_generation,
                                  uint32_t *write_generation) {
    uint32_t mask = 0;
    lock(instance);
    const KernelSharedFifoEnd *end = &instance->fifos->ends[id.index];
    if (end->pipe && kernel_object_same(end->id, id)) {
        const KernelSharedFifo *pipe = &instance->fifos->pipes[end->pipe - 1];
        unsigned access = end->flags & KOPEN_ACCMODE;
        if (access != KOPEN_WRONLY) {
            if (pipe->data.used) mask |= GUEST_EVENT_IN;
            if (!pipe->writers) mask |= GUEST_EVENT_HUP | GUEST_EVENT_RDHUP;
        }
        if (access != KOPEN_RDONLY) {
            if (!pipe->readers) mask |= GUEST_EVENT_ERR;
            else if (pipe->data.used < KERNEL_PIPE_CAP) mask |= GUEST_EVENT_OUT;
        }
        *read_generation = pipe->read_generation;
        *write_generation = pipe->write_generation;
    }
    unlock(instance);
    return mask;
}

static uint32_t file_poll(void *object) {
    FifoFile *file = object;
    uint32_t read_generation, write_generation;
    arm(file->instance);
    return kernel_shared_fifo_ready(file->instance, file->id, &read_generation, &write_generation);
}

static KernelWaiterQueue *file_wait_queue(void *object, int for_write) {
    (void)for_write;
    FifoFile *file = object;
    return &file->watch.queue;
}

static int file_set_flags(void *object, unsigned flags) {
    FifoFile *file = object;
    lock(file->instance);
    KernelSharedFifoEnd *end = end_of(file);
    end->flags = (end->flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    unlock(file->instance);
    return 0;
}

static int file_get_flags(void *object) {
    FifoFile *file = object;
    lock(file->instance);
    int flags = (int)end_of(file)->flags;
    unlock(file->instance);
    return flags;
}

static int64_t file_ioctl(void *object, uint32_t request, void *out) {
    if (request != KERNEL_FIONREAD || !out) return -LINUX_ENOTTY;
    FifoFile *file = object;
    lock(file->instance);
    int32_t count = (int32_t)pipe_of(file)->data.used;
    unlock(file->instance);
    memcpy(out, &count, sizeof(count));
    return 0;
}

static int file_stat(void *object, KernelStat *out) {
    FifoFile *file = object;
    lock(file->instance);
    const KernelSharedFifo *pipe = pipe_of(file);
    *out = (KernelStat){.dev = pipe->device, .ino = pipe->inode, .mode = 0010600, .nlink = 1,
                        .uid = 1000, .gid = 1000, .blksize = 4096};
    unlock(file->instance);
    return 0;
}

static int file_describe(void *object, char *out, size_t size) {
    return kernel_file_inode_name(file_stat, object, out, size);
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    FifoFile *file = object;
    return kernel_object_hold(file->instance->objects, file->id, child, undo);
}

static void file_description_created(void *object, GuestFileDescription *wrapper) {
    FifoFile *file = object;
    file->wrapper = wrapper;
    if (file->instance->description_files) file->instance->description_files[file->id.index] = wrapper;
}

static void file_close(void *object) {
    FifoFile *file = object;
    Instance *instance = file->instance;
    GuestFileDescription **wrappers = instance->description_files;
    if (wrappers && wrappers[file->id.index] == file->wrapper) wrappers[file->id.index] = NULL;
    kernel_wake_unwatch(instance->wake, &file->watch);
    kernel_object_put(instance->objects, file->id);
    kernel_shared_fifo_reap(instance);
    free(file);
}

static const KernelFileOps fifo_ops = {
    .scope = KSCOPE_INSTANCE, .description_created = file_description_created,
    .fork_prepare = file_fork_prepare, .read = file_read, .write = file_write,
    .ioctl = file_ioctl, .poll_mask = file_poll, .wait_queue = file_wait_queue, .set_flags = file_set_flags,
    .get_flags = file_get_flags, .stat = file_stat, .describe = file_describe, .close = file_close,
};

int kernel_shared_fifo_file_id(const GuestFdResource *resource, KernelObjectId *id) {
    if (!resource || resource->ops != &fifo_ops) return 0;
    *id = ((const FifoFile *)resource->metadata)->id;
    return 1;
}

static GuestFdResource bind_file(FifoFile *file, Instance *instance, KernelObjectId id) {
    file->instance = instance;
    file->id = id;
    kernel_wake_watch(instance->wake, &file->watch, &instance->fifos->changed);
    return (GuestFdResource){.metadata = file, .ops = &fifo_ops, .kind = GUEST_FILE_KERNEL};
}

int kernel_shared_fifo_adopt(Instance *instance, KernelObjectId id, GuestFdResource *out) {
    KernelObjectKey key;
    if (!instance || !instance->fifos || kernel_object_key(instance->objects, id, &key) ||
        key.kind != KERNEL_OBJECT_FIFO_END || !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    const KernelSharedFifoEnd *end = &instance->fifos->ends[id.index];
    if (!end->pipe || !kernel_object_same(end->id, id)) return -LINUX_ESTALE;
    FifoFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *out = bind_file(file, instance, id);
    return 0;
}

static uint32_t find_pipe(KernelSharedFifos *store, uint64_t device, uint64_t inode) {
    uint32_t empty = 0;
    for (uint32_t i = 0; i < KERNEL_INSTANCE_FIFOS; ++i) {
        KernelSharedFifo *pipe = &store->pipes[i];
        if (pipe->inode == inode && pipe->device == device) return i + 1;
        if (!empty && !pipe->inode) empty = i + 1;
    }
    return empty;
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
        arm(file->instance);
        lock(file->instance);
        const KernelSharedFifo *pipe = pipe_of(file);
        int partnered = access == KOPEN_RDONLY ? pipe->writers || pipe->writer_opens != peers :
                                                 pipe->readers || pipe->reader_opens != peers;
        unlock(file->instance);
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

int kernel_shared_fifo_open(Instance *instance, uint64_t device, uint64_t inode, unsigned flags,
                            const KernelBlockHooks *block, GuestFdResource *out) {
    unsigned access = flags & KOPEN_ACCMODE;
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
    lock(instance);
    if (store->ends[id.index].pipe) retire_end(store, &store->ends[id.index]);
    uint32_t index = find_pipe(store, device, inode);
    KernelSharedFifo *pipe = index ? &store->pipes[index - 1] : NULL;
    int partnered = 0;
    uint64_t peers = 0;
    if (!pipe) error = -LINUX_ENFILE;
    else if (access == KOPEN_WRONLY && (flags & KOPEN_NONBLOCK) && !pipe->readers) error = -LINUX_ENXIO;
    else {
        pipe->device = device;
        pipe->inode = inode;
        peers = access == KOPEN_RDONLY ? pipe->writer_opens : pipe->reader_opens;
        partnered = access == KOPEN_RDONLY ? pipe->writers != 0 : pipe->readers != 0;
        if (access != KOPEN_WRONLY) {
            ++pipe->readers;
            ++pipe->reader_opens;
            ++pipe->write_generation;
        }
        if (access != KOPEN_RDONLY) {
            ++pipe->writers;
            ++pipe->writer_opens;
            ++pipe->read_generation;
        }
        store->ends[id.index] = (KernelSharedFifoEnd){.id = id, .pipe = index,
                                                     .flags = access | (flags & KOPEN_NONBLOCK)};
        if (store->ends_used <= id.index) store->ends_used = id.index + 1;
    }
    unlock(instance);
    if (error) {
        kernel_object_put(instance->objects, id);
        free(file);
        return error;
    }
    GuestFdResource resource = bind_file(file, instance, id);
    changed(instance, GUEST_EVENT_IN | GUEST_EVENT_OUT);
    if (!partnered && access != KOPEN_RDWR && !(flags & KOPEN_NONBLOCK))
        error = wait_partner(file, access, peers, block);
    if (error) guest_resource_close(resource);
    else *out = resource;
    return error;
}
