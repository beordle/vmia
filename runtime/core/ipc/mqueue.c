// POSIX message queues (mqueue.h, refactor/28-sysv-ipc.md section 9). Linux's ipc/mqueue.c is the
// specification.

#include "core/ipc/mqueue.h"
#include "core/linux_errno.h"
#include "core/fd/files.h"
#include "core/fd/shared_status.h"
#include "core/fs/kernfs.h"
#include "core/fs/mount_space.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"
#include "core/ipc/ipc_area.h"
#include "core/net/netlink.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/task/signal.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SIGEV_SIGNAL_ = 0,
    SIGEV_NONE_ = 1,
    SIGEV_THREAD_ = 2,
    SI_MESGQ_ = -3,
    NOTIFY_WOKENUP_ = 1, // the cookie's last byte: a message came
    NOTIFY_REMOVED_ = 2, // the registration went
    MQ_PRIO_MAX_ = 32768,
    HARD_MSGMAX_ = 65536,
    HARD_MSGSIZEMAX_ = 16 * 1024 * 1024,
    // What a queue's size counts against RLIMIT_MSGQUEUE besides its messages' bytes: Linux's
    // sizeof(struct msg_msg) for each message it may hold, and sizeof(struct posix_msg_tree_node)
    // for each priority it may hold (at most MQ_PRIO_MAX), on 64-bit hosts.
    MSG_OVERHEAD_ = 48,
    NODE_OVERHEAD_ = 48,
    RLIMIT_MSGQUEUE_ = 12,
    FILENT_SIZE_ = 80, // what stat says a queue's file's size is
    MQUEUE_MAGIC_ = 0x19800202,
    ROOT_INO_ = 1,
};

// Linux's struct mq_attr and struct sigevent, the same on x86-64 and aarch64.
typedef struct {
    int64_t mq_flags, mq_maxmsg, mq_msgsize, mq_curmsgs;
    int64_t reserved[4];
} LinuxMqAttr;

typedef struct {
    uint64_t sigev_value;
    int32_t sigev_signo;
    int32_t sigev_notify;
    unsigned char rest[48];
} LinuxSigevent;

// ---- The records -----------------------------------------------------------------------------

static int space_of(Instance *instance, KernelIpcSpace *space) {
    // The descriptions are objects of the instance's table: without one (the macOS worker's own
    // records), there are no queues.
    if (!instance || !instance->sysv || !instance->objects || !instance->processes) return -LINUX_ENOSYS;
    return kernel_ipc_space(instance, space);
}

static KernelMqQueue *queue_at(const KernelIpcSpace *space, uint32_t slot) {
    return &space->area->mq_queues[slot - 1u];
}

static KernelMqOpen *open_at(const KernelIpcSpace *space, uint32_t slot) { return &space->area->mq_opens[slot - 1u]; }

static uint32_t queue_slot(const KernelIpcSpace *space, const KernelMqQueue *queue) {
    return (uint32_t)(queue - space->area->mq_queues) + 1u;
}

static int64_t now_ns(void) { return kernel_clock_realtime_ns(); }

// The queue of that name, if it has not been unlinked.
static uint32_t find_queue(const KernelIpcSpace *space, const char *name) {
    KernelSysvArea *area = space->area;
    KERNEL_SLOT_POOL_FOR_EACH(area, mq_queue_pool, slot) {
        const KernelMqQueue *queue = queue_at(space, slot);
        if (!queue->unlinked && !strcmp(queue->name, name)) return slot;
    }
    return 0;
}

static void free_messages(KernelSysvArea *area, KernelMqQueue *queue) {
    while (queue->first) {
        uint32_t message = queue->first;
        queue->first = area->messages[message - 1].next;
        kernel_ipc_message_free(area, message);
    }
    queue->curmsgs = 0;
    queue->bytes = 0;
}

// What a registration that goes leaves to do once the lock is let go of: SIGEV_THREAD's socket
// hears that it went, and the queue's hold on it goes.
typedef struct {
    KernelObjectId socket;
    unsigned char cookie[KERNEL_MQ_COOKIE];
} Removed;

static void unregister(KernelMqQueue *queue, Removed *removed) {
    if (queue->notify && queue->notify_kind == SIGEV_THREAD_ && removed) {
        removed->socket = queue->notify_socket;
        memcpy(removed->cookie, queue->cookie, sizeof(removed->cookie));
        removed->cookie[KERNEL_MQ_COOKIE - 1] = NOTIFY_REMOVED_;
    }
    queue->notify = 0;
    queue->notify_pid = 0;
    queue->notify_socket = (KernelObjectId){0, 0};
}

// Without the lock: SIGEV_THREAD's message (NOTIFY_REMOVED or NOTIFY_WOKENUP), and its socket let go of.
static void post_cookie(Instance *instance, KernelObjectId socket, const unsigned char cookie[KERNEL_MQ_COOKIE]) {
    if (!kernel_object_valid(socket)) return;
    (void)kernel_netlink_post(instance, socket, cookie, KERNEL_MQ_COOKIE);
    if (kernel_object_inflight_drop(instance->objects, socket)) kernel_netlink_reap(instance);
}

// Under the lock: the records of descriptions whose object no process holds any more go, and with
// them the queues that are unlinked and that no description names. A queue's registration for a
// socket goes with it (its socket hears nothing, as Linux's evicted inode's).
static void reap_locked(const KernelIpcSpace *space, KernelObjectId *drop, size_t *drops, size_t capacity) {
    KernelSysvArea *area = space->area;
    KERNEL_SLOT_POOL_FOR_EACH(area, mq_open_pool, slot) {
        KernelMqOpen *open = open_at(space, slot);
        if (kernel_object_live(space->instance->objects, open->id)) continue;
        KernelMqQueue *queue = queue_at(space, open->queue);
        if (queue->opens) --queue->opens;
        *open = (KernelMqOpen){0};
        KERNEL_SLOT_POOL_FREE(area, mq_open_pool, slot);
    }
    KERNEL_SLOT_POOL_FOR_EACH(area, mq_queue_pool, slot) {
        KernelMqQueue *queue = queue_at(space, slot);
        if (!queue->unlinked || queue->opens) continue;
        if (queue->notify && queue->notify_kind == SIGEV_THREAD_ && *drops < capacity)
            drop[(*drops)++] = queue->notify_socket;
        free_messages(area, queue);
        uint16_t seq = queue->seq;
        *queue = (KernelMqQueue){.seq = seq};
        KERNEL_SLOT_POOL_FREE(area, mq_queue_pool, slot);
    }
}

static void reap(const KernelIpcSpace *space) {
    KernelObjectId drop[KERNEL_MQ_QUEUES];
    size_t drops = 0;
    kernel_ipc_lock(space);
    reap_locked(space, drop, &drops, KERNEL_MQ_QUEUES);
    kernel_ipc_unlock(space);
    int retired = 0;
    for (size_t i = 0; i < drops; ++i) retired |= kernel_object_inflight_drop(space->instance->objects, drop[i]);
    if (retired) kernel_netlink_reap(space->instance);
}

unsigned kernel_mqueue_in_use(Instance *instance) {
    KernelIpcSpace space;
    if (space_of(instance, &space)) return 0;
    reap(&space);
    kernel_ipc_lock(&space);
    unsigned count = space.area->mq_queue_pool.active;
    kernel_ipc_unlock(&space);
    return count;
}

// ---- Descriptions ------------------------------------------------------------------------------

// A process's file of a description: the description's record, the object that makes it the
// instance's, and the watch that wakes its pollers when the queue changes.
typedef struct {
    Instance *instance;
    KernelObjectId id;
    uint32_t slot; // in KernelSysvArea.mq_opens
    KernelWakeWatch watch;
    GuestFileDescription *wrapper;
} MqFile;

static const KernelFileOps mq_ops;

// Under the lock: the description's record and its queue, or NULL when the record is not the
// file's any more (it cannot be while the process holds the object).
static KernelMqQueue *file_queue(const KernelIpcSpace *space, const MqFile *file, KernelMqOpen **open) {
    KernelMqOpen *record = open_at(space, file->slot);
    if (!kernel_object_same(record->id, file->id) || !record->queue) return NULL;
    if (open) *open = record;
    return queue_at(space, record->queue);
}

static int file_space(const MqFile *file, KernelIpcSpace *space) { return space_of(file->instance, space); }

// The file of the description in slot `slot`, whose object `id` this process holds.
static int wrap(Instance *instance, const KernelIpcSpace *space, KernelObjectId id, uint32_t slot, uint32_t queue,
                GuestFdResource *out) {
    MqFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (MqFile){.instance = instance, .id = id, .slot = slot};
    kernel_wake_watch(instance->wake, &file->watch, kernel_ipc_point(space, KERNEL_IPC_MQUEUE, queue - 1u));
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &mq_ops};
    return 0;
}

// Under the lock: a new description of queue `queue` with status flags `flags`, whose object this
// process now holds (the object table's lock is taken under the area's, never the other way).
static int describe_queue(const KernelIpcSpace *space, uint32_t queue, unsigned flags, KernelObjectId *id,
                          uint32_t *slot) {
    KernelSysvArea *area = space->area;
    uint32_t taken = KERNEL_SLOT_POOL_ALLOC(area, mq_open_pool, KERNEL_MQ_OPENS);
    if (!taken) return -LINUX_ENFILE;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_MQUEUE};
    int error = kernel_object_get(space->instance->objects, &key, id);
    if (!error) error = kernel_object_set_slot(space->instance->objects, *id, taken);
    if (error) {
        if (kernel_object_valid(*id)) kernel_object_put(space->instance->objects, *id);
        KERNEL_SLOT_POOL_FREE(area, mq_open_pool, taken);
        return error;
    }
    *open_at(space, taken) = (KernelMqOpen){.id = *id, .queue = queue, .seq = queue_at(space, queue)->seq,
                                             .flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK)};
    ++queue_at(space, queue)->opens;
    *slot = taken;
    return 0;
}

int kernel_mqueue_adopt(Instance *instance, KernelObjectId id, GuestFdResource *out) {
    KernelIpcSpace space;
    if (space_of(instance, &space) || !id.index || id.index >= KERNEL_OBJECTS ||
        !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    kernel_ipc_lock(&space);
    uint32_t slot = kernel_object_slot(instance->objects, id);
    const KernelMqOpen *open = slot && slot <= KERNEL_MQ_OPENS ? open_at(&space, slot) : NULL;
    int same = open && open->queue && kernel_object_same(open->id, id);
    uint32_t queue = same ? open->queue : 0;
    kernel_ipc_unlock(&space);
    if (!same) return -LINUX_ESTALE;
    return wrap(instance, &space, id, slot, queue, out);
}

// The status line a read of a queue's file gives (Linux's mqueue_read_file), as process `observer`
// sees the registered process.
static size_t status_line(const KernelIpcSpace *space, const KernelMqQueue *queue, int32_t observer, char *out,
                          size_t cap) {
    int32_t pid = queue->notify ? kernel_ptable_pid_visible(space->table, observer, queue->notify_pid) : 0;
    unsigned signo = queue->notify && queue->notify_kind == SIGEV_SIGNAL_ ? queue->notify_signo : 0;
    int size = snprintf(out, cap, "QSIZE:%-10llu NOTIFY:%-5d SIGNO:%-5u NOTIFY_PID:%-6d\n",
                        (unsigned long long)queue->bytes, (int)queue->notify_kind, signo, (int)pid);
    return size < 0 ? 0 : (size_t)size < cap ? (size_t)size : cap - 1;
}

static int32_t observer_pid(void) { return kernel_current && kernel_current->process ? kernel_current->process->pid : 0; }

// read and pread: the status line from `*position` on.
static int64_t read_at(MqFile *file, void *buffer, size_t length, uint64_t *position, int advance) {
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    char line[128];
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    KernelMqQueue *queue = file_queue(&space, file, &open);
    if (!queue) {
        kernel_ipc_unlock(&space);
        return -LINUX_EBADF;
    }
    size_t size = status_line(&space, queue, observer_pid(), line, sizeof(line));
    uint64_t at = position ? *position : open->position;
    size_t count = at >= size ? 0 : size - (size_t)at < length ? size - (size_t)at : length;
    memcpy(buffer, line + (count ? at : 0), count);
    if (advance) open->position = at + count;
    queue->atime = now_ns();
    kernel_ipc_unlock(&space);
    return (int64_t)count;
}

static int64_t mq_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    return read_at(object, buffer, length, NULL, 1);
}

static int64_t mq_pread(void *object, void *buffer, size_t length, int64_t offset) {
    if (offset < 0) return -LINUX_EINVAL;
    uint64_t at = (uint64_t)offset;
    return read_at(object, buffer, length, &at, 0);
}

// A queue's file is written only by mq_timedsend (Linux's has no write).
static int64_t mq_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)object, (void)buffer, (void)length, (void)open_flags;
    return -LINUX_EINVAL;
}

static int64_t mq_lseek(void *object, int64_t offset, int whence) {
    enum { SEEK_SET_ = 0, SEEK_CUR_ = 1, SEEK_END_ = 2 };
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    int64_t result = -LINUX_EBADF;
    if (file_queue(&space, file, &open)) {
        int64_t base = whence == SEEK_SET_ ? 0 : whence == SEEK_CUR_ ? (int64_t)open->position
                       : whence == SEEK_END_ ? FILENT_SIZE_ : -1;
        if (base < 0 || offset > INT64_MAX - base || base + offset < 0) result = -LINUX_EINVAL;
        else open->position = (uint64_t)(result = base + offset);
    }
    kernel_ipc_unlock(&space);
    return result;
}

static int mq_ftruncate(void *object, int64_t length) {
    (void)object, (void)length;
    return 0; // Linux's mqueue inode takes any size and keeps its own
}

static uint32_t mq_poll(void *object) {
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return GUEST_EVENT_ERR;
    // Armed before the look: a change after it notifies this process (core/event/wake.h).
    if (file->watch.point) kernel_wake_arm(file->instance->wake, file->watch.point);
    kernel_ipc_lock(&space);
    const KernelMqQueue *queue = file_queue(&space, file, NULL);
    uint32_t mask = 0;
    if (queue) {
        if (queue->curmsgs) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
        if (queue->curmsgs < queue->maxmsg) mask |= GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    }
    kernel_ipc_unlock(&space);
    return mask;
}

static KernelWaiterQueue *mq_wait_queue(void *object, int for_write) {
    (void)for_write;
    MqFile *file = object;
    return file->watch.point ? &file->watch.queue : NULL;
}

static int mq_get_flags(void *object) {
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    int flags = file_queue(&space, file, &open) ? (int)open->flags : -LINUX_EBADF;
    kernel_ipc_unlock(&space);
    return flags;
}

static int mq_set_flags(void *object, unsigned flags) {
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    int error = -LINUX_EBADF;
    if (file_queue(&space, file, &open)) {
        open->flags = (open->flags & ~(uint32_t)KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
        error = 0;
    }
    kernel_ipc_unlock(&space);
    return error;
}

static KernelTimespec timespec_of(int64_t ns) { return (KernelTimespec){ns / 1000000000, ns % 1000000000}; }

static void queue_stat(const KernelMqQueue *queue, KernelStat *out) {
    *out = (KernelStat){.ino = queue->ino, .nlink = 1, .mode = KERNEL_S_IFREG | queue->mode, .uid = queue->uid,
                        .gid = queue->gid, .size = FILENT_SIZE_, .blksize = 4096,
                        .atime = timespec_of(queue->atime), .mtime = timespec_of(queue->mtime),
                        .ctime = timespec_of(queue->ctime)};
}

static int mq_stat(void *object, KernelStat *out) {
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    kernel_ipc_lock(&space);
    const KernelMqQueue *queue = file_queue(&space, file, NULL);
    if (queue) queue_stat(queue, out);
    kernel_ipc_unlock(&space);
    return queue ? 0 : -LINUX_EBADF;
}

// Its name in the queues' directory, as /proc/PID/fd shows it (Linux: the internal mount's root).
static int mq_describe(void *object, char *out, size_t cap) {
    MqFile *file = object;
    KernelIpcSpace space;
    if (file_space(file, &space)) return -LINUX_EBADF;
    kernel_ipc_lock(&space);
    const KernelMqQueue *queue = file_queue(&space, file, NULL);
    int size = queue ? snprintf(out, cap, queue->unlinked ? "/%s (deleted)" : "/%s", queue->name) : -1;
    kernel_ipc_unlock(&space);
    return size < 0 ? -LINUX_EBADF : (size_t)size >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static void mq_description_created(void *object, GuestFileDescription *wrapper) {
    MqFile *file = object;
    file->wrapper = wrapper;
    if (file->instance->description_files)
        guest_description_publish(file->instance->description_files, file->id.index, wrapper);
}

static int mq_fork_prepare(void *object, int32_t child, int undo) {
    MqFile *file = object;
    return kernel_object_hold(file->instance->objects, file->id, child, undo);
}

// The description is the instance's from the start (KERNEL_REMADE_BY_MQUEUE).
static int mq_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    (void)create;
    *id = ((MqFile *)object)->id;
    *identity = 0;
    return 1;
}

// Each descriptor the process closes: its registration goes, as Linux's mqueue_flush_file.
static void mq_flush(void *object) {
    MqFile *file = object;
    KernelIpcSpace space;
    int32_t pid = observer_pid();
    if (!pid || file_space(file, &space)) return;
    Removed removed = {0};
    kernel_ipc_lock(&space);
    KernelMqQueue *queue = file_queue(&space, file, NULL);
    if (queue && queue->notify && queue->notify_pid == pid) unregister(queue, &removed);
    kernel_ipc_unlock(&space);
    post_cookie(file->instance, removed.socket, removed.cookie);
}

static void mq_close(void *object) {
    MqFile *file = object;
    Instance *instance = file->instance;
    kernel_wake_unwatch(instance->wake, &file->watch);
    guest_description_put(file->wrapper ? instance->description_files : NULL, instance->objects, file->id,
                          file->wrapper);
    KernelIpcSpace space;
    if (!space_of(instance, &space)) reap(&space);
    free(file);
}

static const KernelFileOps mq_ops = {
    .scope = KSCOPE_INSTANCE,
    .no_stream_write = 1,
    .read = mq_read,
    .pread = mq_pread,
    .write = mq_write,
    .lseek = mq_lseek,
    .ftruncate = mq_ftruncate,
    .poll_mask = mq_poll,
    .wait_queue = mq_wait_queue,
    .get_flags = mq_get_flags,
    .set_flags = mq_set_flags,
    .stat = mq_stat,
    .describe = mq_describe,
    .description_created = mq_description_created,
    .fork_prepare = mq_fork_prepare,
    .share = mq_share,
    .remade_by = KERNEL_REMADE_BY_MQUEUE,
    .flush = mq_flush,
    .close = mq_close,
};

// ---- Making and opening queues -------------------------------------------------------------------

static int64_t rlimit_msgqueue(KernelTask *task) {
    const KernelCredentials *cred = kernel_task_cred(task);
    KernelProcessTable *table = kernel_process_table(task->process);
    uint64_t limit[2];
    if (!table || kernel_ptable_rlimit(table, task->process->pid, cred, 0, RLIMIT_MSGQUEUE_, NULL, limit, 0, 0, 0))
        return INT64_MAX;
    return limit[0] > INT64_MAX ? INT64_MAX : (int64_t)limit[0];
}

// What a queue of these attributes counts against RLIMIT_MSGQUEUE (Linux's mq_bytes and
// mq_treesize).
static uint64_t queue_cost(int64_t maxmsg, int64_t msgsize) {
    int64_t nodes = maxmsg < MQ_PRIO_MAX_ ? maxmsg : MQ_PRIO_MAX_;
    return (uint64_t)maxmsg * (uint64_t)msgsize + (uint64_t)maxmsg * MSG_OVERHEAD_ + (uint64_t)nodes * NODE_OVERHEAD_;
}

// Under the lock: a new queue `name` (Linux's mqueue_create_attr and mqueue_get_inode), its
// attributes `attr` (NULL: the defaults), its permissions `mode` (the umask applied).
static int make_queue(const KernelIpcSpace *space, KernelTask *task, const char *name, uint32_t mode,
                      const LinuxMqAttr *attr, uint32_t *out) {
    const KernelCredentials *cred = kernel_task_cred(task);
    KernelSysvArea *area = space->area;
    int resource = kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE);
    if (area->mq_queue_pool.active >= KERNEL_MQ_QUEUES) return -LINUX_ENOSPC; // queues_max, and the pool
    int64_t maxmsg = attr ? attr->mq_maxmsg : KERNEL_MQ_MSG_DEFAULT, msgsize = attr ? attr->mq_msgsize : KERNEL_MQ_MSGSIZE_DEFAULT;
    if (maxmsg <= 0 || msgsize <= 0) return -LINUX_EINVAL;
    if (resource ? maxmsg > HARD_MSGMAX_ || msgsize > HARD_MSGSIZEMAX_ : maxmsg > KERNEL_MQ_MSG_MAX || msgsize > KERNEL_MQ_MSGSIZE_MAX)
        return -LINUX_EINVAL;
    // What the user's queues hold already: theirs, counted as they are made.
    uint64_t cost = queue_cost(maxmsg, msgsize), charged = 0;
    KERNEL_SLOT_POOL_FOR_EACH(area, mq_queue_pool, slot) {
        const KernelMqQueue *queue = queue_at(space, slot);
        if (queue->user == cred->uid) charged += queue_cost(queue->maxmsg, queue->msgsize);
    }
    if ((int64_t)(charged + cost) > rlimit_msgqueue(task)) return -LINUX_EMFILE;
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(area, mq_queue_pool, KERNEL_MQ_QUEUES);
    if (!slot) return -LINUX_ENOSPC;
    KernelMqQueue *queue = queue_at(space, slot);
    int64_t now = now_ns();
    *queue = (KernelMqQueue){.seq = queue->seq, .mode = mode & 07777, .uid = cred->fsuid, .gid = cred->fsgid,
                             .user = cred->uid, .maxmsg = maxmsg, .msgsize = msgsize, .atime = now, .mtime = now,
                             .ctime = now, .ino = ((uint64_t)queue->seq << 16 | slot) + ROOT_INO_};
    ++queue->seq;
    snprintf(queue->name, sizeof(queue->name), "%s", name);
    *out = slot;
    return 0;
}

// What a description's access mode lets it do (Linux's FMODE_READ and FMODE_WRITE): O_RDWR|O_WRONLY,
// which only O_CREAT of a new queue lets through, neither.
static int readable(unsigned flags) {
    return (flags & KOPEN_ACCMODE) == KOPEN_RDONLY || (flags & KOPEN_ACCMODE) == KOPEN_RDWR;
}
static int writable(unsigned flags) {
    return (flags & KOPEN_ACCMODE) == KOPEN_WRONLY || (flags & KOPEN_ACCMODE) == KOPEN_RDWR;
}

static unsigned may_of(unsigned flags) {
    switch (flags & KOPEN_ACCMODE) {
    case KOPEN_RDONLY: return KERNEL_MAY_READ;
    case KOPEN_WRONLY: return KERNEL_MAY_WRITE;
    default: return KERNEL_MAY_READ | KERNEL_MAY_WRITE;
    }
}

// Under the lock: the queue `name` opened as `flags` say (Linux's prepare_open), made if O_CREAT
// asks and it is not there; then its description, which this process holds.
static int open_queue(const KernelIpcSpace *space, KernelTask *task, const char *name, unsigned flags, uint32_t mode,
                      const LinuxMqAttr *attr, KernelObjectId *id, uint32_t *slot, uint32_t *queue_out) {
    uint32_t queue = find_queue(space, name);
    int error, made = !queue;
    if (made) {
        if (!(flags & KOPEN_CREAT)) return -LINUX_ENOENT;
        if ((error = make_queue(space, task, name, mode, attr, &queue))) return error;
    } else {
        if ((flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        if ((flags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
        const KernelMqQueue *found = queue_at(space, queue);
        if ((error = kernel_cred_permission(kernel_task_cred(task), found->mode, found->uid, found->gid, may_of(flags))))
            return error;
    }
    if ((error = describe_queue(space, queue, flags, id, slot))) {
        // A queue this call made goes again with the error (the caller reaps it).
        if (made) queue_at(space, queue)->unlinked = 1;
        return error;
    }
    *queue_out = queue;
    return 0;
}

// mq_open's name: one component under the queues' directory (Linux's lookup in its root): ENOENT
// for an empty one, EACCES for "/" inside it or "." and "..", ENAMETOOLONG beyond NAME_MAX.
static int queue_name(const GuestMemory *memory, uint64_t address, char *out, size_t cap) {
    char path[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, path, sizeof(path));
    if (error) return error;
    const char *name = path;
    if (*name == '/') ++name; // what libc strips Linux's syscall sees unstripped: both are names
    else if (!*name) return -LINUX_ENOENT;
    if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return -LINUX_EACCES;
    if (strlen(name) > KERNEL_MQ_NAME) return -LINUX_ENAMETOOLONG;
    snprintf(out, cap, "%s", name);
    return 0;
}

static int64_t mq_open_call(KernelTask *task, GuestFdTable *table, uint64_t name_address, uint64_t raw_flags,
                            uint64_t mode, uint64_t attr_address) {
    const GuestMemory *memory = task->process->memory;
    LinuxMqAttr attr;
    if (attr_address && guest_copy_in(memory, attr_address, &attr, sizeof(attr))) return -LINUX_EFAULT;
    KernelIpcSpace space;
    int error = space_of(task->process->instance, &space);
    if (error) return error;
    char name[KERNEL_MQ_NAME + 1];
    if ((error = queue_name(memory, name_address, name, sizeof(name)))) return error;
    unsigned flags = (unsigned)kernel_open_flags_from_arch(kernel_call_machine(task, task->process->machine), raw_flags);
    const KernelFiles *files = kernel_task_files(task);
    uint32_t umask = files ? kernel_files_umask(files) : 022;
    KernelObjectId id;
    uint32_t slot = 0, queue = 0;
    reap(&space);
    kernel_ipc_lock(&space);
    error = open_queue(&space, task, name, flags, (uint32_t)mode & ~umask, attr_address ? &attr : NULL, &id, &slot,
                       &queue);
    kernel_ipc_unlock(&space);
    if (error) {
        reap(&space);
        return error;
    }
    GuestFdResource resource;
    if ((error = wrap(task->process->instance, &space, id, slot, queue, &resource))) {
        kernel_object_put(space.instance->objects, id);
        reap(&space);
        return error;
    }
    return guest_fd_add(table, resource, GUEST_FD_CLOEXEC);
}

static int64_t mq_unlink_call(KernelTask *task, uint64_t name_address) {
    KernelIpcSpace space;
    int error = space_of(task->process->instance, &space);
    if (error) return error;
    char name[KERNEL_MQ_NAME + 1];
    if ((error = queue_name(task->process->memory, name_address, name, sizeof(name)))) return error;
    const KernelCredentials *cred = kernel_task_cred(task);
    kernel_ipc_lock(&space);
    uint32_t slot = find_queue(&space, name);
    if (!slot) {
        error = -LINUX_ENOENT;
    } else {
        // The queues' directory is root's, 01777: its owner, root, or the queue's owner may take a
        // name away (EACCES from mq_unlink where unlink(2) through a mount says EPERM).
        KernelMqQueue *queue = queue_at(&space, slot);
        if (!kernel_cred_owns(cred, queue->uid) && !kernel_cred_owns(cred, 0)) error = -LINUX_EACCES;
        else queue->unlinked = 1;
    }
    kernel_ipc_unlock(&space);
    reap(&space);
    return error;
}

// ---- Sending and receiving -----------------------------------------------------------------------

// The description `fd` names, as a queue's: EBADF for another file.
static int use_queue(GuestFdTable *table, int64_t fd, GuestFileDescription **description, MqFile **file) {
    if (fd < 0 || fd > INT32_MAX) return -LINUX_EBADF;
    int error = guest_fd_use(table, (int)fd, description);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(*description);
    if (resource->kind != GUEST_FILE_KERNEL || resource->ops != &mq_ops) {
        guest_file_release(*description);
        return -LINUX_EBADF;
    }
    *file = resource->metadata;
    return 0;
}

// An absolute CLOCK_REALTIME deadline (mq_timedsend's and mq_timedreceive's): 0 with *deadline in
// realtime nanoseconds (-1 for none), -EFAULT or -EINVAL.
static int absolute_deadline(const GuestMemory *memory, uint64_t address, int64_t *deadline) {
    *deadline = -1;
    if (!address) return 0;
    int64_t time[2];
    if (guest_copy_in(memory, address, time, sizeof(time))) return -LINUX_EFAULT;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -LINUX_EINVAL;
    *deadline = time[0] > (INT64_MAX - time[1]) / 1000000000 ? INT64_MAX : time[0] * 1000000000 + time[1];
    return 0;
}

// The monotonic deadline of a sleep until realtime `deadline` (-1: none), looked at again after
// each wake: a change of the realtime clock moves it, as Linux's hrtimer on CLOCK_REALTIME.
static int64_t monotonic_deadline(int64_t deadline) {
    if (deadline < 0) return -1;
    int64_t now = now_ns(), mono = kernel_clock_monotonic_ns();
    if (deadline <= now) return mono;
    return deadline - now > INT64_MAX - mono ? INT64_MAX : mono + (deadline - now);
}

// What a message that made a queue non-empty notifies, once the lock is let go of.
typedef struct {
    int kind; // 0: nothing; else SIGEV_* + 1
    int32_t pid;
    uint32_t signo;
    uint64_t value;
    KernelObjectId socket;
    unsigned char cookie[KERNEL_MQ_COOKIE];
} Notice;

static void deliver(KernelTask *task, Instance *instance, const Notice *notice) {
    if (notice->kind == SIGEV_THREAD_ + 1) {
        post_cookie(instance, notice->socket, notice->cookie);
        return;
    }
    if (notice->kind != SIGEV_SIGNAL_ + 1 || !notice->signo) return; // Linux sends no signal 0
    KernelSignalTarget target;
    // The registered process as it sees itself; no permission check: the kernel sends it.
    if (kernel_ptable_kill_targets(instance->processes, notice->pid, notice->pid, &target, 1) != 1) return;
    const KernelCredentials *cred = kernel_task_cred(task);
    LinuxSignalfdSiginfo info = {.ssi_signo = notice->signo, .ssi_code = SI_MESGQ_,
                                 .ssi_pid = (uint32_t)task->process->pid, .ssi_uid = cred ? cred->uid : 0,
                                 .ssi_int = (int32_t)notice->value, .ssi_ptr = notice->value};
    (void)kernel_process_queue_signal(instance->processes, task, &target, 0, &info);
}

// Under the lock: `message` (index + 1) on `queue`, after those of its priority and before those of
// lower ones.
static void insert_message(KernelSysvArea *area, KernelMqQueue *queue, uint32_t message, int64_t priority) {
    uint32_t *link = &queue->first;
    while (*link && area->messages[*link - 1].type >= priority) link = &area->messages[*link - 1].next;
    area->messages[message - 1].next = *link;
    *link = message;
}

static int64_t mq_send_call(KernelTask *task, GuestFdTable *table, int64_t fd, uint64_t pointer, uint64_t length,
                            uint64_t priority, uint64_t timeout) {
    const GuestMemory *memory = task->process->memory;
    int64_t deadline;
    int error = absolute_deadline(memory, timeout, &deadline);
    if (error) return error;
    if (priority >= MQ_PRIO_MAX_) return -LINUX_EINVAL;
    GuestFileDescription *description;
    MqFile *file;
    if ((error = use_queue(table, fd, &description, &file))) return error;
    KernelIpcSpace space;
    int64_t result = space_of(file->instance, &space);
    unsigned char *text = NULL;
    KernelIpcSleep stack, *sleeper = NULL;
    Notice notice = {0};
    if (result) goto out;
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    KernelMqQueue *queue = file_queue(&space, file, &open);
    unsigned flags = queue ? open->flags : 0;
    int64_t msgsize = queue ? queue->msgsize : 0;
    uint32_t index = queue ? queue_slot(&space, queue) - 1u : 0;
    kernel_ipc_unlock(&space);
    if (!queue || !writable(flags)) {
        result = -LINUX_EBADF;
        goto out;
    }
    if (length > (uint64_t)msgsize) {
        result = -LINUX_EMSGSIZE;
        goto out;
    }
    // The message is the caller's before the queue is looked at (Linux's load_msg).
    if (length && (!(text = malloc(length)) || guest_copy_in(memory, pointer, text, length))) {
        result = text ? -LINUX_EFAULT : -LINUX_ENOMEM;
        goto out;
    }
    sleeper = kernel_ipc_sleep_begin(&space, task, &stack, KERNEL_IPC_MQUEUE, index);
    for (;;) {
        kernel_ipc_sleep_arm(&space, sleeper);
        kernel_ipc_lock(&space);
        queue = file_queue(&space, file, &open);
        if (queue->curmsgs < queue->maxmsg) {
            uint32_t message = kernel_ipc_message_new(space.area, (int64_t)priority, text, (uint32_t)length);
            if (!message) {
                result = -LINUX_ENOMEM; // the area's pool: Linux's allocation of the message
                kernel_ipc_unlock(&space);
                break;
            }
            insert_message(space.area, queue, message, (int64_t)priority);
            ++queue->curmsgs;
            queue->bytes += length;
            queue->atime = queue->mtime = queue->ctime = now_ns();
            // From empty to not, with no receiver asleep for it (Linux's __do_notify): the
            // registered process hears of it once, and its registration goes.
            if (queue->notify && queue->curmsgs == 1 && !queue->receivers) {
                notice = (Notice){.kind = queue->notify_kind + 1, .pid = queue->notify_pid,
                                  .signo = queue->notify_signo, .value = queue->notify_value,
                                  .socket = queue->notify_socket};
                memcpy(notice.cookie, queue->cookie, sizeof(notice.cookie));
                notice.cookie[KERNEL_MQ_COOKIE - 1] = NOTIFY_WOKENUP_;
                queue->notify = 0;
                queue->notify_pid = 0;
                queue->notify_socket = (KernelObjectId){0, 0};
            }
            kernel_ipc_unlock(&space);
            kernel_ipc_notify(&space, KERNEL_IPC_MQUEUE, index);
            result = 0;
            break;
        }
        flags = open->flags;
        kernel_ipc_unlock(&space);
        if (flags & KOPEN_NONBLOCK) {
            result = -LINUX_EAGAIN;
            break;
        }
        if (deadline >= 0 && now_ns() >= deadline) {
            result = -LINUX_ETIMEDOUT;
            break;
        }
        result = kernel_ipc_sleep_wait(sleeper, task, monotonic_deadline(deadline), 0);
        if (result == -LINUX_EAGAIN) continue; // the deadline: looked at again on the realtime clock
        if (result) break;
    }
    kernel_ipc_sleep_end(&space, sleeper, &stack);
out:
    free(text);
    guest_file_release(description);
    if (!result) deliver(task, file->instance, &notice);
    return result;
}

static int64_t mq_receive_call(KernelTask *task, GuestFdTable *table, int64_t fd, uint64_t pointer, uint64_t length,
                               uint64_t priority_address, uint64_t timeout) {
    const GuestMemory *memory = task->process->memory;
    int64_t deadline;
    int error = absolute_deadline(memory, timeout, &deadline);
    if (error) return error;
    GuestFileDescription *description;
    MqFile *file;
    if ((error = use_queue(table, fd, &description, &file))) return error;
    KernelIpcSpace space;
    int64_t result = space_of(file->instance, &space);
    unsigned char *text = NULL;
    KernelIpcSleep stack, *sleeper = NULL;
    uint32_t got = 0;
    int64_t got_priority = 0;
    if (result) goto out;
    kernel_ipc_lock(&space);
    KernelMqOpen *open = NULL;
    KernelMqQueue *queue = file_queue(&space, file, &open);
    unsigned flags = queue ? open->flags : 0;
    int64_t msgsize = queue ? queue->msgsize : 0;
    uint32_t index = queue ? queue_slot(&space, queue) - 1u : 0;
    kernel_ipc_unlock(&space);
    if (!queue || !readable(flags)) {
        result = -LINUX_EBADF;
        goto out;
    }
    if (length < (uint64_t)msgsize) {
        result = -LINUX_EMSGSIZE;
        goto out;
    }
    if (!(text = malloc((size_t)msgsize))) {
        result = -LINUX_ENOMEM;
        goto out;
    }
    sleeper = kernel_ipc_sleep_begin(&space, task, &stack, KERNEL_IPC_MQUEUE, index);
    int counted = 0; // this call is among the queue's receivers
    for (;;) {
        kernel_ipc_sleep_arm(&space, sleeper);
        kernel_ipc_lock(&space);
        queue = file_queue(&space, file, &open);
        if (queue->first) {
            uint32_t message = queue->first;
            KernelSysvMessage *found = &space.area->messages[message - 1];
            got = found->size;
            got_priority = found->type;
            kernel_ipc_message_read(space.area, found, text, got);
            queue->first = found->next;
            kernel_ipc_message_free(space.area, message);
            --queue->curmsgs;
            queue->bytes -= got;
            queue->atime = queue->ctime = now_ns();
            if (counted) --queue->receivers;
            kernel_ipc_unlock(&space);
            kernel_ipc_notify(&space, KERNEL_IPC_MQUEUE, index);
            result = 0;
            break;
        }
        flags = open->flags;
        int stop = (flags & KOPEN_NONBLOCK) || (deadline >= 0 && now_ns() >= deadline);
        if (stop && counted) --queue->receivers;
        else if (!stop && !counted) ++queue->receivers;
        counted = !stop;
        kernel_ipc_unlock(&space);
        if (stop) {
            result = (flags & KOPEN_NONBLOCK) ? -LINUX_EAGAIN : -LINUX_ETIMEDOUT;
            break;
        }
        result = kernel_ipc_sleep_wait(sleeper, task, monotonic_deadline(deadline), 0);
        if (result == -LINUX_EAGAIN) continue;
        if (result) {
            // A signal, or a park: this call runs again from the start, and counts itself again.
            kernel_ipc_lock(&space);
            if ((queue = file_queue(&space, file, NULL)) && queue->receivers) --queue->receivers;
            kernel_ipc_unlock(&space);
            break;
        }
    }
    kernel_ipc_sleep_end(&space, sleeper, &stack);
    // Taken off the queue already: a fault loses it, as Linux's store_msg after msg_get.
    if (!result) {
        uint32_t prio = (uint32_t)got_priority;
        result = (priority_address && guest_copy_out(memory, priority_address, &prio, sizeof(prio))) ||
                         (got && guest_copy_out(memory, pointer, text, got))
                     ? -LINUX_EFAULT
                     : (int64_t)got;
    }
out:
    free(text);
    guest_file_release(description);
    return result;
}

// ---- Notification and attributes -----------------------------------------------------------------

// Whether the registered process is still there: one that ended had its descriptors closed (its
// registration went, mq_flush), unless its host process died without; then it goes here.
static int registrant_alive(const KernelIpcSpace *space, const KernelMqQueue *queue) {
    KernelPidRecord record;
    return !kernel_ptable_get(space->table, queue->notify_pid, &record) && record.kind == KERNEL_PID_PROCESS &&
           record.state != KERNEL_PID_ZOMBIE;
}

static int64_t mq_notify_call(KernelTask *task, GuestFdTable *table, int64_t fd, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    LinuxSigevent event;
    if (address && guest_copy_in(memory, address, &event, sizeof(event))) return -LINUX_EFAULT;
    KernelObjectId socket = {0, 0};
    unsigned char cookie[KERNEL_MQ_COOKIE] = {0};
    Instance *instance = task->process->instance;
    if (address) {
        if (event.sigev_notify != SIGEV_NONE_ && event.sigev_notify != SIGEV_SIGNAL_ &&
            event.sigev_notify != SIGEV_THREAD_)
            return -LINUX_EINVAL;
        if (event.sigev_notify == SIGEV_SIGNAL_ && (event.sigev_signo < 0 || event.sigev_signo > 64))
            return -LINUX_EINVAL;
        if (event.sigev_notify == SIGEV_THREAD_) {
            // The cookie, and the netlink socket it goes to, which the queue holds from now on.
            if (guest_copy_in(memory, event.sigev_value, cookie, sizeof(cookie))) return -LINUX_EFAULT;
            GuestFileDescription *description;
            int error = guest_fd_use(table, event.sigev_signo, &description);
            if (error) return error;
            // Linux's netlink_getsockbyfilp: ENOTSOCK for a file that is no socket, EINVAL for a
            // socket of another family.
            const GuestFdResource *resource = guest_file_resource(description);
            KernelStat stat;
            int is_socket = resource->kind == GUEST_FILE_KERNEL && resource->ops->stat &&
                            !resource->ops->stat(resource->metadata, &stat) &&
                            (stat.mode & KERNEL_S_IFMT) == KERNEL_S_IFSOCK;
            error = !is_socket ? -LINUX_ENOTSOCK : kernel_netlink_description(resource, &socket);
            guest_file_release(description);
            if (error) return error;
            if (!instance || kernel_object_inflight_take(instance->objects, socket)) return -LINUX_EBADF;
        }
    }
    GuestFileDescription *description;
    MqFile *file;
    int error = use_queue(table, fd, &description, &file);
    KernelIpcSpace space;
    if (!error) error = space_of(file->instance, &space);
    Removed removed = {0};
    if (!error) {
        int32_t pid = task->process->pid;
        kernel_ipc_lock(&space);
        KernelMqQueue *queue = file_queue(&space, file, NULL);
        if (!queue) {
            error = -LINUX_EBADF;
        } else if (!address) {
            if (queue->notify && queue->notify_pid == pid) {
                unregister(queue, &removed);
                queue->atime = queue->ctime = now_ns();
            }
        } else if (queue->notify && registrant_alive(&space, queue)) {
            error = -LINUX_EBUSY;
        } else {
            if (queue->notify) unregister(queue, &removed); // its process ended without closing it
            queue->notify = 1;
            queue->notify_kind = (uint8_t)event.sigev_notify;
            queue->notify_pid = pid;
            queue->notify_signo = (uint32_t)event.sigev_signo;
            queue->notify_value = event.sigev_value;
            queue->notify_socket = socket;
            memcpy(queue->cookie, cookie, sizeof(cookie));
            socket = (KernelObjectId){0, 0}; // the queue's now
            queue->atime = queue->ctime = now_ns();
        }
        kernel_ipc_unlock(&space);
        guest_file_release(description);
    }
    if (kernel_object_valid(socket) && kernel_object_inflight_drop(instance->objects, socket))
        kernel_netlink_reap(instance);
    if (!error) post_cookie(file->instance, removed.socket, removed.cookie);
    return error;
}

static int64_t mq_getsetattr_call(KernelTask *task, GuestFdTable *table, int64_t fd, uint64_t new_address,
                                  uint64_t old_address) {
    const GuestMemory *memory = task->process->memory;
    LinuxMqAttr update;
    if (new_address) {
        if (guest_copy_in(memory, new_address, &update, sizeof(update))) return -LINUX_EFAULT;
        if (update.mq_flags & ~(int64_t)KOPEN_NONBLOCK) return -LINUX_EINVAL;
    }
    GuestFileDescription *description;
    MqFile *file;
    int error = use_queue(table, fd, &description, &file);
    if (error) return error;
    KernelIpcSpace space;
    LinuxMqAttr old = {0};
    if (!(error = space_of(file->instance, &space))) {
        kernel_ipc_lock(&space);
        KernelMqOpen *open = NULL;
        KernelMqQueue *queue = file_queue(&space, file, &open);
        if (!queue) {
            error = -LINUX_EBADF;
        } else {
            old = (LinuxMqAttr){.mq_flags = open->flags & KOPEN_NONBLOCK, .mq_maxmsg = queue->maxmsg,
                                .mq_msgsize = queue->msgsize, .mq_curmsgs = queue->curmsgs};
            if (new_address) {
                open->flags = (open->flags & ~(uint32_t)KOPEN_NONBLOCK) | ((uint32_t)update.mq_flags & KOPEN_NONBLOCK);
                queue->atime = queue->ctime = now_ns();
            }
        }
        kernel_ipc_unlock(&space);
    }
    guest_file_release(description);
    if (!error && old_address && guest_copy_out(memory, old_address, &old, sizeof(old))) error = -LINUX_EFAULT;
    return error;
}

int64_t kernel_mqueue_call(KernelTask *task, GuestFdTable *table, unsigned operation, const uint64_t args[6]) {
    if (!table) return -LINUX_ENOSYS;
    // A send or receive may park (core/event/park.h): until it sleeps it has changed nothing a run
    // again would not change the same way.
    int waits = operation == KERNEL_MQ_TIMEDSEND || operation == KERNEL_MQ_TIMEDRECEIVE;
    int was_open = waits ? kernel_park_open(task) : 0;
    int64_t result;
    switch (operation) {
    case KERNEL_MQ_OPEN: result = mq_open_call(task, table, args[0], args[1], args[2], args[3]); break;
    case KERNEL_MQ_UNLINK: result = mq_unlink_call(task, args[0]); break;
    case KERNEL_MQ_TIMEDSEND:
        result = mq_send_call(task, table, (int64_t)args[0], args[1], args[2], args[3], args[4]);
        break;
    case KERNEL_MQ_TIMEDRECEIVE:
        result = mq_receive_call(task, table, (int64_t)args[0], args[1], args[2], args[3], args[4]);
        break;
    case KERNEL_MQ_NOTIFY: result = mq_notify_call(task, table, (int64_t)args[0], args[1]); break;
    case KERNEL_MQ_GETSETATTR: result = mq_getsetattr_call(task, table, (int64_t)args[0], args[1], args[2]); break;
    default: result = -LINUX_ENOSYS; break;
    }
    if (waits) kernel_park_close(task, was_open);
    return result;
}

// ---- The mqueue file system ----------------------------------------------------------------------
//
// Every mount shows the instance's queues (Linux's per-IPC-namespace superblock): a directory of
// mode 01777 owned by root, whose regular files are the queues. Opening one is opening the queue
// (its description, as mq_open's); making one with open(O_CREAT) makes a queue of the default
// attributes; unlink takes its name away. Nothing else can be made in it.

static const KernelFsOps mqueue_fs_ops;

static int fs_name(KernelFsNode dir, const char *path, char *out, size_t cap) {
    int error = kernel_generated_path(dir, path, out, cap);
    if (error) return error;
    if (strchr(out, '/')) return -LINUX_ENOENT;
    return strlen(out) > KERNEL_MQ_NAME ? -LINUX_ENAMETOOLONG : 0;
}

static int fs_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner;
    Instance *instance = fs;
    KernelIpcSpace space;
    int error = space_of(instance, &space);
    if (error) return error;
    char name[KERNEL_PATH_MAX];
    if ((error = fs_name(dir, path, name, sizeof(name)))) return error;
    if (!*name) {
        reap(&space);
        kernel_ipc_lock(&space);
        size_t count = 2, capacity = 2 + space.area->mq_queue_pool.active;
        KernelDirEntry *entries = calloc(capacity, sizeof(*entries));
        if (entries) {
            entries[0] = (KernelDirEntry){".", ROOT_INO_, KERNEL_DT_DIR};
            entries[1] = (KernelDirEntry){"..", ROOT_INO_, KERNEL_DT_DIR};
            KERNEL_SLOT_POOL_FOR_EACH(space.area, mq_queue_pool, slot) {
                const KernelMqQueue *queue = queue_at(&space, slot);
                if (queue->unlinked || count >= capacity) continue;
                entries[count] = (KernelDirEntry){.ino = queue->ino, .type = KERNEL_DT_REG};
                snprintf(entries[count].name, sizeof(entries[count].name), "%s", queue->name);
                ++count;
            }
        }
        kernel_ipc_unlock(&space);
        if (!entries) return -LINUX_ENOMEM;
        return kernel_listing_open(&mqueue_fs_ops, fs, name, entries, count, ROOT_INO_, MQUEUE_MAGIC_, kflags, out);
    }
    KernelTask *task = kernel_current;
    if (!task) return -LINUX_EPERM;
    KernelObjectId id;
    uint32_t slot = 0, queue = 0;
    reap(&space);
    kernel_ipc_lock(&space);
    // The permission was the core's to check, from the queue's stat; the open is the queue's.
    uint32_t found = find_queue(&space, name);
    if (!found) {
        error = (kflags & KOPEN_CREAT) ? open_queue(&space, task, name, (unsigned)kflags, mode, NULL, &id, &slot, &queue)
                                       : -LINUX_ENOENT;
    } else if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) {
        error = -LINUX_EEXIST;
    } else {
        queue = found;
        error = describe_queue(&space, found, (unsigned)kflags, &id, &slot);
    }
    kernel_ipc_unlock(&space);
    if (!error) error = wrap(instance, &space, id, slot, queue, &out->resource);
    if (error && slot) kernel_object_put(instance->objects, id);
    if (error) reap(&space);
    return error;
}

static int fs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow;
    KernelIpcSpace space;
    int error = space_of(fs, &space);
    if (error) return error;
    char name[KERNEL_PATH_MAX];
    if ((error = fs_name(dir, path, name, sizeof(name)))) return error;
    if (!*name) {
        *out = (KernelStat){.ino = ROOT_INO_, .nlink = 2, .mode = KERNEL_S_IFDIR | 01777, .blksize = 4096};
        return 0;
    }
    kernel_ipc_lock(&space);
    uint32_t slot = find_queue(&space, name);
    if (slot) queue_stat(queue_at(&space, slot), out);
    kernel_ipc_unlock(&space);
    return slot ? 0 : -LINUX_ENOENT;
}

static int fs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)fs, (void)dir, (void)path;
    *out = (KernelStatfs){.f_type = MQUEUE_MAGIC_, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}

// The core checked the directory and its sticky bit (core/task/cred.h, kernel_cred_may_delete).
static int fs_unlink(void *fs, KernelFsNode dir, const char *path, int remove_directory) {
    KernelIpcSpace space;
    int error = space_of(fs, &space);
    if (error) return error;
    char name[KERNEL_PATH_MAX];
    if ((error = fs_name(dir, path, name, sizeof(name)))) return error;
    if (!*name) return remove_directory ? -LINUX_EBUSY : -LINUX_EISDIR;
    kernel_ipc_lock(&space);
    uint32_t slot = find_queue(&space, name);
    if (slot && remove_directory) error = -LINUX_ENOTDIR;
    else if (slot) queue_at(&space, slot)->unlinked = 1;
    else error = -LINUX_ENOENT;
    kernel_ipc_unlock(&space);
    reap(&space);
    return error;
}

static int fs_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    KernelIpcSpace space;
    int error = space_of(fs, &space);
    if (error) return error;
    char name[KERNEL_PATH_MAX];
    if ((error = fs_name(dir, path, name, sizeof(name)))) return error;
    if (!*name) return -LINUX_EPERM;
    kernel_ipc_lock(&space);
    uint32_t slot = find_queue(&space, name);
    if (slot) {
        KernelMqQueue *queue = queue_at(&space, slot);
        queue->mode = mode & 07777;
        queue->ctime = now_ns();
    }
    kernel_ipc_unlock(&space);
    return slot ? 0 : -LINUX_ENOENT;
}

static int fs_owns(void *fs, const GuestFdResource *file) {
    return file->ops == &mq_ops || kernel_generated_owns(&mqueue_fs_ops, fs, file);
}

static int fs_adopt(void *fs, Instance *instance, KernelObjectId id, uint64_t identity, GuestFdResource *out) {
    return kernel_generated_adopt(&mqueue_fs_ops, fs, instance, id, identity, MQUEUE_MAGIC_, out);
}

static const KernelFsOps mqueue_fs_ops = {
    .concurrent = 1, .open = fs_open, .stat = fs_stat, .statfs = fs_statfs, .unlink = fs_unlink, .chmod = fs_chmod,
    .owns = fs_owns, .adopt_description = fs_adopt, .describe = kernel_generated_describe,
    .node_of = kernel_generated_node_of, .node_release = kernel_generated_node_release,
};

static int mqueue_mount(Instance *instance, GuestFdTable *files, const char *source, const char *data,
                        KernelMountRecord *record) {
    (void)files, (void)source, (void)data, (void)record;
    KernelIpcSpace space;
    return space_of(instance, &space) ? -LINUX_ENODEV : 0;
}

static void mqueue_unmount(Instance *instance, const KernelMountRecord *record, int force) {
    (void)instance, (void)record, (void)force;
}

static int mqueue_attach(Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                         KernelFsNode *root, const struct KernelFiles *files) {
    (void)record;
    (void)files;
    *fs = instance;
    *ops = &mqueue_fs_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void mqueue_detach(void *fs) { (void)fs; }

const KernelFsType kernel_mqueue_type = {
    .name = "mqueue", .nodev = 1, .mount = mqueue_mount, .unmount = mqueue_unmount,
    .attach = mqueue_attach, .detach = mqueue_detach,
};
