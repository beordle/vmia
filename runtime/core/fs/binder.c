// The 64-bit Android Binder device ABI. Each open owns one endpoint in an
// instance-local Binder domain. Guest addresses are only used by the worker
// that owns the receiving address space.
#include "binder.h"

#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/unix_socket.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define BINDER_IO(dir, type, nr, size) ((uint32_t)(dir) << 30 | (uint32_t)(size) << 16 | (type) << 8 | (nr))
#define BC(nr, size) BINDER_IO((size) != 0, 'c', nr, size)
#define BR(nr, size) BINDER_IO((size) ? 2u : 0u, 'r', nr, size)
#define BTYPE(a, b) ((uint32_t)(a) << 24 | (b) << 16 | ('*' << 8) | 0x85u)
enum {
    BINDER_WRITE_READ = BINDER_IO(3, 'b', 1, 48),
    BINDER_SET_MAX_THREADS = BINDER_IO(1, 'b', 5, 4),
    BINDER_SET_CONTEXT_MGR = BINDER_IO(1, 'b', 7, 4),
    BINDER_THREAD_EXIT = BINDER_IO(1, 'b', 8, 4),
    BINDER_VERSION = BINDER_IO(3, 'b', 9, 4),
    BINDER_SET_CONTEXT_MGR_EXT = BINDER_IO(1, 'b', 13, 24),
    BINDER_ENABLE_ONEWAY_SPAM_DETECTION = BINDER_IO(1, 'b', 16, 4),
    BC_TRANSACTION = BC(0, 64), BC_REPLY = BC(1, 64),
    BC_FREE_BUFFER = BC(3, 8),
    BC_INCREFS = BC(4, 4), BC_ACQUIRE = BC(5, 4), BC_RELEASE = BC(6, 4), BC_DECREFS = BC(7, 4),
    BC_INCREFS_DONE = BC(8, 16), BC_ACQUIRE_DONE = BC(9, 16),
    BC_REGISTER_LOOPER = BC(11, 0), BC_ENTER_LOOPER = BC(12, 0), BC_EXIT_LOOPER = BC(13, 0),
    BC_REQUEST_DEATH_NOTIFICATION = BC(14, 12), BC_CLEAR_DEATH_NOTIFICATION = BC(15, 12),
    BC_DEAD_BINDER_DONE = BC(16, 8), BC_TRANSACTION_SG = BC(17, 72), BC_REPLY_SG = BC(18, 72),
    BR_TRANSACTION = BR(2, 64), BR_REPLY = BR(3, 64), BR_DEAD_REPLY = BR(5, 0),
    BR_TRANSACTION_COMPLETE = BR(6, 0), BR_INCREFS = BR(7, 16), BR_ACQUIRE = BR(8, 16),
    BR_RELEASE = BR(9, 16), BR_DECREFS = BR(10, 16),
    BR_DEAD_BINDER = BR(15, 8), BR_CLEAR_DEATH_NOTIFICATION_DONE = BR(16, 8),
    BR_FAILED_REPLY = BR(17, 0),
    BINDER_TYPE_BINDER = BTYPE('s', 'b'), BINDER_TYPE_WEAK_BINDER = BTYPE('w', 'b'),
    BINDER_TYPE_HANDLE = BTYPE('s', 'h'), BINDER_TYPE_WEAK_HANDLE = BTYPE('w', 'h'),
    BINDER_TYPE_FD = BTYPE('f', 'd'), BINDER_TYPE_PTR = BTYPE('p', 't'),
    BINDER_BUFFER_HAS_PARENT = 1,
    TF_ONE_WAY = 1, TF_ACCEPT_FDS = 0x10, TF_CLEAR_BUF = 0x20, FLAT_ACCEPTS_FDS = 0x100,
    TX_QUEUED = 1, TX_DELIVERED, TX_REPLIED,
    RIGHT_TMPFS = 1, RIGHT_HOST, RIGHT_UNIX,
    PROC_MAPPED = 1,
    BINDER_MAP_MAX = 4 * 1024 * 1024,
};
#undef BINDER_IO
#undef BC
#undef BR
#undef BTYPE

typedef struct {
    uint64_t write_size, write_consumed, write_buffer, read_size, read_consumed, read_buffer;
} BinderWriteRead;

typedef struct {
    uint64_t target, cookie;
    uint32_t code, flags;
    int32_t sender_pid;
    uint32_t sender_euid;
    uint64_t data_size, offsets_size, data, offsets;
} BinderTransaction;

typedef struct {
    uint32_t type, flags;
    uint64_t value, cookie;
} BinderObject;

typedef struct {
    uint32_t type, flags;
    uint64_t buffer, length, parent, parent_offset;
} BinderBuffer;

_Static_assert(sizeof(BinderWriteRead) == 48, "binder_write_read ABI");
_Static_assert(sizeof(BinderTransaction) == 64, "binder_transaction_data ABI");
_Static_assert(sizeof(BinderObject) == 24, "flat_binder_object ABI");
_Static_assert(sizeof(BinderBuffer) == 40, "binder_buffer_object ABI");

typedef struct {
    Instance *instance;
    uint32_t id, domain;
    int32_t pid;
    _Atomic unsigned flags;
    KernelWakeWatch watch;
    uint64_t address, size;
    int64_t backing;
    unsigned char *view;
} BinderFile;

const char *const kernel_binder_names[KERNEL_BINDER_DOMAINS] = {"binder", "hwbinder", "vndbinder"};

static void lock(Instance *instance) {
    kernel_ptable_lock_word(instance->processes, &instance->binder->lock);
}

static void unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->binder->lock); }

static void wake(Instance *instance) {
    kernel_wake_notify(instance->wake, &instance->binder->changed, GUEST_EVENT_IN);
}

static int owned(const BinderFile *file) {
    return kernel_current && kernel_current->process->pid == file->pid;
}

static uint32_t binder_uid(void) { return kernel_current->cred.euid; }

static uint32_t word_size(uint32_t command) { return (command >> 16) & 0x3fff; }

static uint64_t align_buffer(uint64_t size) { return (size + 7) & ~(uint64_t)7; }

static KernelBinderThread *thread_of(KernelBinder *binder, uint32_t proc, int32_t tid, int create) {
    KernelBinderThread *free_thread = NULL;
    for (unsigned i = 0; i < KERNEL_BINDER_THREADS; ++i) {
        KernelBinderThread *thread = &binder->threads[i];
        if (thread->proc == proc && thread->tid == tid) return thread;
        if (!thread->proc && !free_thread) free_thread = thread;
    }
    if (!create || !free_thread) return NULL;
    *free_thread = (KernelBinderThread){.proc = proc, .tid = tid};
    return free_thread;
}

static int post(KernelBinder *binder, uint32_t proc, int32_t tid, uint32_t command, uint64_t ptr, uint64_t cookie) {
    for (unsigned i = 0; i < KERNEL_BINDER_EVENTS; ++i) {
        if (binder->events[i].proc) continue;
        binder->events[i] = (KernelBinderEvent){
            .proc = proc, .command = command, .tid = tid, .sequence = ++binder->sequence,
            .pointer = ptr, .cookie = cookie,
        };
        return 0;
    }
    return -LINUX_ENOSPC;
}

static KernelBinderRef *find_ref(KernelBinder *binder, uint32_t proc, uint32_t node) {
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i)
        if (binder->refs[i].proc == proc && binder->refs[i].node == node) return &binder->refs[i];
    return NULL;
}

static uint32_t find_node(KernelBinder *binder, uint32_t owner, const BinderObject *object) {
    unsigned available = 0;
    for (unsigned i = 0; i < KERNEL_BINDER_NODES; ++i) {
        const KernelBinderNode *node = &binder->nodes[i];
        if (node->owner == owner && node->pointer == object->value)
            return node->cookie == object->cookie ? i + 1 : 0;
        if (!node->owner && !node->pointer && !available) available = i + 1;
    }
    if (available) {
        binder->nodes[available - 1] = (KernelBinderNode){
            .owner = owner, .flags = object->flags, .pointer = object->value, .cookie = object->cookie,
        };
    }
    return available;
}

static int add_ref(KernelBinder *binder, uint32_t proc, uint32_t id) {
    if (find_ref(binder, proc, id)) return 0;
    KernelBinderNode *node = &binder->nodes[id - 1];
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) {
        KernelBinderRef *ref = &binder->refs[i];
        if (ref->proc) continue;
        int error = post(binder, node->owner, 0, BR_INCREFS, node->pointer, node->cookie);
        if (!error) error = post(binder, node->owner, 0, BR_ACQUIRE, node->pointer, node->cookie);
        if (error) return error;
        *ref = (KernelBinderRef){.proc = proc, .node = id, .strong = 1, .weak = 1};
        return 0;
    }
    return -LINUX_ENOSPC;
}

static void release_right(Instance *instance, const KernelBinderFd *right) {
    if (right->kind == RIGHT_TMPFS) kernel_object_inflight_drop(instance->objects, right->description);
    if (right->kind == RIGHT_HOST) instance->release_handle(instance, right->broker_hold);
    if (right->kind == RIGHT_UNIX)
        kernel_unix_drop(instance->unix_sockets, right->endpoint, KERNEL_TRANSPORT_OWNER_PID);
}

static void release_rights(Instance *instance, KernelBinderTransaction *tx) {
    for (unsigned i = 0; i < tx->fd_count; ++i) release_right(instance, &tx->fds[i]);
    tx->fd_count = 0;
}

static int hold_fd(BinderFile *file, KernelBinderTransaction *tx, uint32_t offset, int fd) {
    if (tx->fd_count == KERNEL_BINDER_FDS) return -LINUX_EMFILE;
    GuestFdTable *table = kernel_process_fds(kernel_current->process);
    GuestFileDescription *description = guest_fd_acquire(table, fd);
    if (!description) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(description);
    Instance *instance = file->instance;
    KernelBinderFd right = {.offset = offset};
    uint32_t endpoint;
    unsigned open_flags;
    int unix_socket = instance->unix_sockets && kernel_unix_file(resource, &endpoint, &open_flags);
    int status = unix_socket ? 0 : kernel_tmpfs_share_file(resource, NULL, 0, &right.description);
    if (unix_socket) {
        right.kind = RIGHT_UNIX;
        right.endpoint = endpoint;
        right.flags = open_flags;
        status = kernel_unix_hold(instance->unix_sockets, endpoint, KERNEL_TRANSPORT_OWNER_PID);
    } else if (status > 0) {
        right.kind = RIGHT_TMPFS;
        status = kernel_object_inflight_take(instance->objects, right.description);
    } else if (!status) {
        int64_t native = instance->unix_host_handle ? instance->unix_host_handle(resource)
                       : resource->kind == GUEST_FILE_NATIVE ? (int64_t)resource->handle : -1;
        if (native < 0 || !instance->hold_handle || !instance->fetch_handle || !instance->open_handle ||
            !instance->release_handle) status = -LINUX_EOPNOTSUPP;
        else {
            int flags = resource->ops && resource->ops->get_flags
                      ? resource->ops->get_flags(resource->metadata) : KOPEN_RDWR;
            right.kind = RIGHT_HOST;
            right.flags = flags < 0 ? KOPEN_RDWR : (unsigned)flags;
            status = instance->hold_handle(instance, native, &right.broker_hold);
        }
    }
    guest_file_release(description);
    if (!status) tx->fds[tx->fd_count++] = right;
    return status;
}

static int translate_object(BinderFile *file, KernelBinderTransaction *tx, BinderObject *object, uint32_t offset,
                            int accept_fds) {
    KernelBinder *binder = file->instance->binder;
    uint32_t id;
    int weak;
    switch (object->type) {
    case BINDER_TYPE_BINDER: case BINDER_TYPE_WEAK_BINDER:
        if (!object->value) return object->cookie ? -LINUX_EINVAL : 0;
        weak = object->type == BINDER_TYPE_WEAK_BINDER;
        id = find_node(binder, tx->from, object);
        break;
    case BINDER_TYPE_HANDLE: case BINDER_TYPE_WEAK_HANDLE:
        weak = object->type == BINDER_TYPE_WEAK_HANDLE;
        id = (uint32_t)object->value;
        if (!id || id > KERNEL_BINDER_NODES || !find_ref(binder, tx->from, id)) return -LINUX_EINVAL;
        break;
    case BINDER_TYPE_FD:
        return accept_fds ? hold_fd(file, tx, offset, (int32_t)object->value) : -LINUX_EPERM;
    default:
        return -LINUX_EOPNOTSUPP;
    }
    if (!id) return -LINUX_ENOSPC;
    KernelBinderNode *node = &binder->nodes[id - 1];
    if (!node->owner) return -LINUX_EPIPE;
    if (node->owner != tx->to) {
        int error = add_ref(binder, tx->to, id);
        if (error) return error;
        object->type = weak ? BINDER_TYPE_WEAK_HANDLE : BINDER_TYPE_HANDLE;
        object->value = id;
        object->cookie = 0;
    } else {
        object->type = weak ? BINDER_TYPE_WEAK_BINDER : BINDER_TYPE_BINDER;
        object->value = node->pointer;
        object->cookie = node->cookie;
    }
    return 0;
}

static KernelBinderTransaction *pending_reply(KernelBinder *binder, uint32_t proc, int32_t tid) {
    KernelBinderTransaction *pending = NULL;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (tx->state != TX_DELIVERED || tx->one_way || tx->response_to || tx->to != proc || tx->to_tid != tid)
            continue;
        if (!pending || pending->sequence < tx->sequence) pending = tx;
    }
    return pending;
}

static void finish_request(KernelBinderTransaction *tx) {
    tx->state = tx->buffer_live ? TX_REPLIED : 0;
}

// Synchronous callbacks return to the waiting thread when the target is an
// ancestor of this transaction, rather than waiting for a process looper.
static int32_t target_thread(KernelBinder *binder, KernelBinderTransaction *parent, uint32_t target) {
    for (unsigned depth = 0; parent && depth < KERNEL_BINDER_TRANSACTIONS; ++depth) {
        if (parent->from == target) return parent->from_tid;
        parent = pending_reply(binder, parent->from, parent->from_tid);
    }
    return 0;
}

static uint64_t parcel_offset(const KernelBinderTransaction *tx, uint64_t index) {
    uint64_t offset;
    memcpy(&offset, tx->payload + align_buffer(tx->data_size) + index * sizeof(offset), sizeof(offset));
    return offset;
}

static int buffer_at(const KernelBinderTransaction *tx, uint64_t index, BinderBuffer *buffer) {
    uint64_t where = parcel_offset(tx, index);
    if (where > tx->data_size || tx->data_size - where < sizeof(*buffer)) return -LINUX_EINVAL;
    memcpy(buffer, tx->payload + where, sizeof(*buffer));
    return buffer->type == BINDER_TYPE_PTR ? 0 : -LINUX_EINVAL;
}

// The receiver may fix up the preceding buffer, or resume at an ancestor
// after the slot that linked the last child. This prevents overlapping fixups.
static int validate_parent(const KernelBinderTransaction *tx, const BinderBuffer *buffer, uint64_t index,
                           uint64_t last) {
    if (buffer->parent >= index) return -LINUX_EINVAL;
    uint64_t minimum = 0;
    while (last != buffer->parent) {
        BinderBuffer previous;
        if (last >= index || buffer_at(tx, last, &previous) || !(previous.flags & BINDER_BUFFER_HAS_PARENT))
            return -LINUX_EINVAL;
        minimum = previous.parent_offset + sizeof(uint64_t);
        last = previous.parent;
    }
    BinderBuffer parent;
    if (buffer_at(tx, last, &parent) || buffer->parent_offset < minimum ||
        buffer->parent_offset > parent.length || parent.length - buffer->parent_offset < sizeof(uint64_t))
        return -LINUX_EINVAL;
    return 0;
}

static int copy_buffer(KernelBinderTransaction *tx, const GuestMemory *memory, uint64_t index, uint64_t offset,
                       uint64_t last, uint64_t *next, uint64_t limit) {
    BinderBuffer buffer;
    memcpy(&buffer, tx->payload + offset, sizeof(buffer));
    if ((buffer.flags & ~BINDER_BUFFER_HAS_PARENT) || buffer.length > limit - *next ||
        align_buffer(buffer.length) > limit - *next)
        return -LINUX_EINVAL;
    if ((buffer.flags & BINDER_BUFFER_HAS_PARENT) && validate_parent(tx, &buffer, index, last))
        return -LINUX_EINVAL;
    if (buffer.length && guest_copy_in(memory, buffer.buffer, tx->payload + *next, (size_t)buffer.length))
        return -LINUX_EFAULT;
    buffer.buffer = *next; // a relative offset, patched to the receiver's mapping when delivered
    *next += align_buffer(buffer.length);
    memcpy(tx->payload + offset, &buffer, sizeof(buffer));
    return 0;
}

static int queue_transaction(BinderFile *file, const GuestMemory *memory, const BinderTransaction *data, int reply,
                             uint64_t extra) {
    Instance *instance = file->instance;
    KernelBinder *binder = instance->binder;
    int32_t tid = kernel_current->tid;
    uint32_t to = 0, node = 0, target = (uint32_t)data->target;
    int accept_fds = 0;
    KernelBinderTransaction *pending = pending_reply(binder, file->id, tid);
    if (reply) {
        if (pending) {
            to = pending->from;
            accept_fds = (pending->flags & TF_ACCEPT_FDS) != 0;
        }
    } else if (!target) {
        to = binder->managers[file->domain];
        if (to) accept_fds = (binder->procs[to - 1].object_flags & FLAT_ACCEPTS_FDS) != 0;
    } else if (target <= KERNEL_BINDER_NODES && find_ref(binder, file->id, target)) {
        KernelBinderNode *dest = &binder->nodes[target - 1];
        to = dest->owner;
        node = target;
        accept_fds = (dest->flags & FLAT_ACCEPTS_FDS) != 0;
    }
    if (!to || !(binder->procs[to - 1].flags & PROC_MAPPED)) {
        if (reply && pending) finish_request(pending);
        return post(binder, file->id, tid, BR_DEAD_REPLY, 0, 0);
    }
    if (data->data_size > KERNEL_BINDER_PAYLOAD ||
        data->offsets_size > KERNEL_BINDER_PAYLOAD - align_buffer(data->data_size) ||
        data->offsets_size % sizeof(uint64_t) || extra % sizeof(uint64_t) ||
        extra > KERNEL_BINDER_PAYLOAD - align_buffer(data->data_size) - data->offsets_size)
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    uint64_t padded = align_buffer(data->data_size);
    KernelBinderTransaction *tx = NULL;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i)
        if (!binder->transactions[i].state) { tx = &binder->transactions[i]; break; }
    if (!tx) return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    memset(tx, 0, offsetof(KernelBinderTransaction, payload));
    tx->from = file->id;
    tx->to = to;
    tx->from_tid = tid;
    tx->one_way = !reply && (data->flags & TF_ONE_WAY);
    tx->to_tid = reply ? pending->from_tid : tx->one_way ? 0 : target_thread(binder, pending, to);
    tx->code = data->code;
    tx->flags = data->flags;
    tx->node = node;
    tx->sender_uid = binder_uid();
    tx->data_size = (uint32_t)data->data_size;
    tx->offsets_size = (uint32_t)data->offsets_size;
    tx->extra_size = (uint32_t)extra;
    if (reply) tx->response_to = 1;
    if ((data->data_size && guest_copy_in(memory, data->data, tx->payload, (size_t)data->data_size)) ||
        (data->offsets_size && guest_copy_in(memory, data->offsets, tx->payload + padded, (size_t)data->offsets_size)))
        return -LINUX_EFAULT;
    memset(tx->payload + data->data_size, 0, (size_t)(padded - data->data_size));
    uint64_t next = padded + data->offsets_size, limit = next + extra;
    memset(tx->payload + next, 0, (size_t)extra);
    uint64_t previous = 0, last_buffer = UINT64_MAX;
    int error = 0;
    for (uint64_t i = 0; !error && i < data->offsets_size / sizeof(uint64_t); ++i) {
        uint64_t offset = parcel_offset(tx, i);
        BinderObject object;
        if (offset < previous || (offset & 3) || offset > data->data_size || data->data_size - offset < sizeof(object)) {
            error = -LINUX_EINVAL;
            break;
        }
        memcpy(&object, tx->payload + offset, sizeof(object));
        if (object.type == BINDER_TYPE_PTR) {
            error = data->data_size - offset < sizeof(BinderBuffer) ? -LINUX_EINVAL
                         : copy_buffer(tx, memory, i, offset, last_buffer, &next, limit);
            last_buffer = i;
            previous = offset + sizeof(BinderBuffer);
        } else {
            error = translate_object(file, tx, &object, (uint32_t)offset, accept_fds);
            memcpy(tx->payload + offset, &object, sizeof(object));
            previous = offset + sizeof(object);
        }
    }
    if (!error) error = post(binder, file->id, tid, BR_TRANSACTION_COMPLETE, 0, 0);
    if (error) {
        release_rights(instance, tx);
        if (reply) {
            post(binder, pending->from, pending->from_tid, BR_FAILED_REPLY, 0, 0);
            finish_request(pending);
        }
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    }
    tx->state = TX_QUEUED;
    tx->sequence = ++binder->sequence;
    if (reply) finish_request(pending);
    return 0;
}

static void free_buffer(BinderFile *file, uint64_t address) {
    KernelBinder *binder = file->instance->binder;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (!tx->buffer_live || tx->to != file->id || address != file->address + tx->buffer_offset) continue;
        if (tx->flags & TF_CLEAR_BUF) {
            uint64_t size = align_buffer(tx->data_size) + tx->offsets_size;
            memset(file->view + tx->buffer_offset, 0, (size_t)size);
            host_memory_publish(file->backing, tx->buffer_offset, size);
        }
        tx->buffer_live = 0;
        if (tx->one_way || tx->state == TX_REPLIED || tx->response_to) tx->state = 0;
        return;
    }
}

static void thread_exit(Instance *instance, uint32_t proc, int32_t tid) {
    KernelBinder *binder = instance->binder;
    KernelBinderThread *thread = thread_of(binder, proc, tid, 0);
    if (thread) *thread = (KernelBinderThread){0};
    for (unsigned i = 0; i < KERNEL_BINDER_EVENTS; ++i)
        if (binder->events[i].proc == proc && binder->events[i].tid == tid) binder->events[i].proc = 0;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (!tx->state || tx->to != proc || tx->to_tid != tid) continue;
        if (!tx->response_to && !tx->one_way && tx->state != TX_REPLIED && tx->from)
            post(binder, tx->from, tx->from_tid, BR_DEAD_REPLY, 0, 0);
        release_rights(instance, tx);
        finish_request(tx);
    }
}

static int command(BinderFile *file, const GuestMemory *memory, uint32_t code, const void *data) {
    KernelBinder *binder = file->instance->binder;
    int32_t tid = kernel_current->tid;
    uint64_t address;
    switch (code) {
    case BC_TRANSACTION: case BC_REPLY: case BC_TRANSACTION_SG: case BC_REPLY_SG: {
        BinderTransaction tx;
        uint64_t extra = 0;
        memcpy(&tx, data, sizeof(tx));
        if (word_size(code) > sizeof(tx)) memcpy(&extra, (const unsigned char *)data + sizeof(tx), sizeof(extra));
        return queue_transaction(file, memory, &tx, code == BC_REPLY || code == BC_REPLY_SG, extra);
    }
    case BC_FREE_BUFFER:
        memcpy(&address, data, sizeof(address));
        free_buffer(file, address);
        return 0;
    case BC_INCREFS: case BC_ACQUIRE: case BC_RELEASE: case BC_DECREFS: {
        uint32_t id;
        memcpy(&id, data, sizeof(id));
        KernelBinderRef *ref = find_ref(binder, file->id, id);
        if (ref) {
            uint32_t *count = code == BC_ACQUIRE || code == BC_RELEASE ? &ref->strong : &ref->weak;
            if (code == BC_INCREFS || code == BC_ACQUIRE) {
                if (*count < UINT32_MAX) ++*count;
            } else if (*count > 1) --*count;
        }
        return 0;
    }
    case BC_INCREFS_DONE: case BC_ACQUIRE_DONE: case BC_DEAD_BINDER_DONE:
        return 0;
    case BC_REQUEST_DEATH_NOTIFICATION: case BC_CLEAR_DEATH_NOTIFICATION: {
        uint32_t id;
        uint64_t cookie;
        memcpy(&id, data, sizeof(id));
        memcpy(&cookie, (const unsigned char *)data + sizeof(id), sizeof(cookie));
        KernelBinderRef *ref = find_ref(binder, file->id, id);
        if (!ref) return 0;
        if (code == BC_CLEAR_DEATH_NOTIFICATION) {
            if (ref->death_requested && ref->death_cookie == cookie) {
                ref->death_requested = 0;
                return post(binder, file->id, 0, BR_CLEAR_DEATH_NOTIFICATION_DONE, cookie, 0);
            }
        } else if (!ref->death_requested) {
            ref->death_requested = 1;
            ref->death_cookie = cookie;
            if (!binder->nodes[id - 1].owner)
                return post(binder, file->id, 0, BR_DEAD_BINDER, cookie, 0);
        }
        return 0;
    }
    case BC_REGISTER_LOOPER: case BC_ENTER_LOOPER: case BC_EXIT_LOOPER: {
        KernelBinderThread *thread = thread_of(binder, file->id, tid, 1);
        if (!thread) return -LINUX_ENOSPC;
        thread->looper = code != BC_EXIT_LOOPER;
        return 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

static int write_commands(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    unsigned char payload[72];
    while (io->write_consumed < io->write_size) {
        uint32_t code;
        uint64_t available = io->write_size - io->write_consumed;
        uint64_t address = io->write_buffer + io->write_consumed;
        if (available < sizeof(code)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, address, &code, sizeof(code))) return -LINUX_EFAULT;
        uint32_t size = word_size(code);
        if (size > sizeof(payload) || available - sizeof(code) < size) return -LINUX_EINVAL;
        if (size && guest_copy_in(memory, address + sizeof(code), payload, size)) return -LINUX_EFAULT;
        lock(file->instance);
        int error = command(file, memory, code, payload);
        unlock(file->instance);
        if (error) return error;
        io->write_consumed += sizeof(code) + size;
        wake(file->instance);
    }
    return 0;
}

static uint64_t buffer_size(const KernelBinderTransaction *tx) {
    uint64_t length = align_buffer(tx->data_size) + tx->offsets_size + tx->extra_size;
    return length ? length : 8;
}

static uint64_t buffer_offset(const BinderFile *file, uint64_t length) {
    const KernelBinder *binder = file->instance->binder;
    uint64_t at = 0;
    while (at <= file->size && length <= file->size - at) {
        uint64_t next = at;
        for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
            const KernelBinderTransaction *tx = &binder->transactions[i];
            if (!tx->buffer_live || tx->to != file->id) continue;
            uint64_t end = tx->buffer_offset + buffer_size(tx);
            if (tx->buffer_offset < at + length && end > next) next = end;
        }
        if (at == next) return at;
        at = next;
    }
    return UINT64_MAX;
}

static int receive_fd(BinderFile *file, const KernelBinderFd *right) {
    Instance *instance = file->instance;
    GuestFdTable *table = kernel_process_fds(kernel_current->process);
    if (right->kind == RIGHT_TMPFS)
        return kernel_tmpfs_install_right(instance, table, right->description, GUEST_FD_CLOEXEC);
    if (right->kind == RIGHT_UNIX)
        return kernel_unix_install_right(instance->unix_sockets, table, right->endpoint, right->flags, 1);
    int64_t handle;
    int error = instance->fetch_handle(instance, right->broker_hold, 0, &handle);
    if (error) return error;
    GuestFdResource resource;
    error = instance->open_handle(instance, handle, right->flags, &resource);
    return error ? error : guest_fd_add(table, resource, GUEST_FD_CLOEXEC);
}

static int32_t sender_pid(const BinderFile *file, const KernelBinderTransaction *tx) {
    if (!tx->from || tx->one_way || tx->response_to) return 0;
    Instance *instance = file->instance;
    return kernel_ptable_pid_visible(instance->processes, file->pid, instance->binder->procs[tx->from - 1].pid);
}

static void fixup_buffers(const KernelBinderTransaction *tx, unsigned char *view, uint64_t base) {
    for (uint64_t i = 0; i < tx->offsets_size / sizeof(uint64_t); ++i) {
        BinderBuffer buffer;
        if (buffer_at(tx, i, &buffer)) continue;
        uint64_t address = base + buffer.buffer;
        uint64_t offset = parcel_offset(tx, i) + offsetof(BinderBuffer, buffer);
        memcpy(view + offset, &address, sizeof(address));
        if (buffer.flags & BINDER_BUFFER_HAS_PARENT) {
            BinderBuffer parent;
            if (!buffer_at(tx, buffer.parent, &parent))
                memcpy(view + parent.buffer + buffer.parent_offset, &address, sizeof(address));
        }
    }
}

static int deliver(BinderFile *file, const GuestMemory *memory, uint64_t address, KernelBinderTransaction *tx) {
    KernelBinder *binder = file->instance->binder;
    uint32_t code = tx->response_to ? BR_REPLY : BR_TRANSACTION;
    unsigned char output[sizeof(code) + sizeof(BinderTransaction)];
    int32_t tid = kernel_current->tid;
    uint64_t length = buffer_size(tx), at = buffer_offset(file, length);
    if (!file->view || at == UINT64_MAX) {
        if (!tx->one_way && !tx->response_to && tx->from)
            post(binder, tx->from, tx->from_tid, BR_FAILED_REPLY, 0, 0);
        release_rights(file->instance, tx);
        tx->state = 0;
        code = BR_FAILED_REPLY;
        return guest_copy_out(memory, address, &code, sizeof(code)) ? -LINUX_EFAULT : (int)sizeof(code);
    }
    uint64_t ptr = 0, cookie = 0;
    if (!tx->response_to) {
        if (tx->node) {
            ptr = binder->nodes[tx->node - 1].pointer;
            cookie = binder->nodes[tx->node - 1].cookie;
        } else {
            ptr = binder->procs[file->id - 1].pointer;
            cookie = binder->procs[file->id - 1].cookie;
        }
    }
    BinderTransaction data = {
        .target = ptr, .cookie = cookie, .code = tx->code, .flags = tx->flags, .sender_pid = sender_pid(file, tx),
        .sender_euid = kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, tx->sender_uid),
        .data_size = tx->data_size, .offsets_size = tx->offsets_size,
        .data = file->address + at, .offsets = file->address + at + align_buffer(tx->data_size),
    };
    memcpy(output, &code, sizeof(code));
    memcpy(output + sizeof(code), &data, sizeof(data));
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(output), GUEST_WRITE) != sizeof(output))
        return -LINUX_EFAULT;
    unsigned char *view = file->view + at;
    if (tx->data_size || tx->offsets_size) memcpy(view, tx->payload, (size_t)length);
    else memset(view, 0, (size_t)length);
    fixup_buffers(tx, view, data.data);
    int descriptors[KERNEL_BINDER_FDS], error = 0;
    unsigned installed = 0;
    while (installed < tx->fd_count) {
        const KernelBinderFd *right = &tx->fds[installed];
        int fd = receive_fd(file, right);
        if (fd < 0) {
            error = fd;
            break;
        }
        descriptors[installed++] = fd;
        uint64_t value = (uint32_t)fd;
        memcpy(view + right->offset + offsetof(BinderObject, value), &value, sizeof(value));
    }
    if (!error) {
        host_memory_publish(file->backing, at, length);
        error = guest_copy_out(memory, address, output, sizeof(output));
    }
    if (error) {
        GuestFdTable *table = kernel_process_fds(kernel_current->process);
        while (installed) guest_fd_close(table, descriptors[--installed]);
        if (error == -LINUX_EFAULT) return error;
        if (!tx->one_way && !tx->response_to && tx->from)
            post(binder, tx->from, tx->from_tid, BR_FAILED_REPLY, 0, 0);
        release_rights(file->instance, tx);
        tx->state = 0;
        code = BR_FAILED_REPLY;
        return guest_copy_out(memory, address, &code, sizeof(code)) ? -LINUX_EFAULT : (int)sizeof(code);
    }
    release_rights(file->instance, tx);
    tx->buffer_offset = (uint32_t)at;
    tx->buffer_live = 1;
    tx->to_tid = tid;
    tx->state = TX_DELIVERED;
    return (int)sizeof(output);
}

static int pending_oneway(const KernelBinder *binder, const KernelBinderTransaction *queued) {
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        const KernelBinderTransaction *tx = &binder->transactions[i];
        if (tx->buffer_live && tx->one_way && tx->to == queued->to && tx->node == queued->node) return 1;
    }
    return 0;
}

static void ready_work(BinderFile *file, KernelBinderEvent **event, KernelBinderTransaction **tx) {
    KernelBinder *binder = file->instance->binder;
    int32_t tid = kernel_current->tid;
    *event = NULL;
    *tx = NULL;
    KernelBinderThread *thread = thread_of(binder, file->id, tid, 0);
    int looper = thread && thread->looper && !pending_reply(binder, file->id, tid);
    for (unsigned i = 0; i < KERNEL_BINDER_EVENTS; ++i) {
        KernelBinderEvent *candidate = &binder->events[i];
        if (candidate->proc != file->id || (candidate->tid && candidate->tid != tid)) continue;
        if (!*event || (*event)->sequence > candidate->sequence) *event = candidate;
    }
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *candidate = &binder->transactions[i];
        if (candidate->state != TX_QUEUED || candidate->to != file->id) continue;
        if (candidate->to_tid ? candidate->to_tid != tid : !looper) continue;
        if (*event && (*event)->sequence < candidate->sequence) continue;
        if (candidate->one_way && pending_oneway(binder, candidate)) continue;
        if (!*tx || (*tx)->sequence > candidate->sequence) *tx = candidate;
    }
    if (*tx) *event = NULL;
}

static int read_one(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    KernelBinderEvent *event;
    KernelBinderTransaction *tx;
    ready_work(file, &event, &tx);
    uint64_t address = io->read_buffer + io->read_consumed;
    uint64_t available = io->read_size - io->read_consumed;
    if (event) {
        unsigned char output[sizeof(uint32_t) + 2 * sizeof(uint64_t)];
        size_t size = sizeof(event->command) + word_size(event->command);
        if (available < size) return -LINUX_ENOSPC;
        memcpy(output, &event->command, sizeof(event->command));
        memcpy(output + sizeof(event->command), &event->pointer, sizeof(event->pointer));
        memcpy(output + sizeof(event->command) + sizeof(event->pointer), &event->cookie, sizeof(event->cookie));
        if (guest_copy_out(memory, address, output, size)) return -LINUX_EFAULT;
        event->proc = 0;
        return (int)size;
    }
    if (!tx) return -LINUX_EAGAIN;
    if (available < sizeof(uint32_t) + sizeof(BinderTransaction)) return -LINUX_ENOSPC;
    return deliver(file, memory, address, tx);
}

static int read_available(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    lock(file->instance);
    int result = read_one(file, memory, io);
    int nonblock = (file->flags & KOPEN_NONBLOCK) != 0;
    unlock(file->instance);
    if (result > 0) {
        io->read_consumed += (uint64_t)result;
        wake(file->instance);
        return 0;
    }
    if (result == -LINUX_EAGAIN && !nonblock) return 1;
    return result;
}

// ioctl can park while another worker is servicing a request. Its byte cursors
// are already visible when this happens, so a retry resumes after the writes.
static int64_t read_commands(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    int result = read_available(file, memory, io);
    if (result != 1) return result;
    KernelTask *task = kernel_current;
    KernelWake *relay = file->instance->wake;
    if (kernel_park_may(task)) {
        KernelParkWait *slot = kernel_park_reserve(task, 1);
        if (slot) {
            slot->queue = &file->watch.queue;
            slot->waiter.interest_mask = GUEST_EVENT_IN;
            kernel_wq_add(slot->queue, &slot->waiter);
            kernel_wake_arm(relay, file->watch.point);
            result = read_available(file, memory, io);
            if (result == 1) return kernel_park_hold(task, 1, 0, NULL, -1);
            kernel_park_drop(slot, 1);
            return result;
        }
        return -LINUX_ENOMEM;
    }
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&file->watch.queue, &waiter);
    kernel_wake_arm(relay, file->watch.point);
    while (result == 1) {
        kernel_blocker_reset(&blocker);
        result = read_available(file, memory, io);
        if (result != 1) break;
        kernel_block_begin(task);
        int error = kernel_blocker_wait_interruptible(&blocker, -1);
        kernel_block_end(task);
        if (error) result = error;
    }
    kernel_wq_remove(&file->watch.queue, &waiter);
    kernel_blocker_destroy(&blocker);
    return result;
}

static int64_t write_read(BinderFile *file, const GuestMemory *memory, uint64_t argument) {
    BinderWriteRead io;
    if (guest_copy_in(memory, argument, &io, sizeof(io))) return -LINUX_EFAULT;
    if (io.write_consumed > io.write_size || io.read_consumed > io.read_size ||
        (io.write_size && !guest_user_range((GuestAddress){io.write_buffer}, io.write_size)) ||
        (io.read_size && !guest_user_range((GuestAddress){io.read_buffer}, io.read_size)))
        return -LINUX_EINVAL;
    if (guest_memory_prefix(memory, (GuestAddress){argument}, sizeof(io), GUEST_WRITE) != sizeof(io))
        return -LINUX_EFAULT;
    int64_t result = write_commands(file, memory, &io);
    if (!result && io.read_consumed < io.read_size) result = read_commands(file, memory, &io);
    return guest_copy_out(memory, argument, &io, sizeof(io)) ? -LINUX_EFAULT : result;
}

static int64_t binder_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    BinderFile *file = object;
    if (!owned(file) || !file->id) return -LINUX_EINVAL;
    Instance *instance = file->instance;
    KernelBinder *binder = instance->binder;
    uint32_t value;
    switch (request) {
    case BINDER_VERSION:
        value = 8;
        return guest_copy_out(memory, argument, &value, sizeof(value));
    case BINDER_SET_MAX_THREADS: case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
        return guest_copy_in(memory, argument, &value, sizeof(value));
    case BINDER_THREAD_EXIT:
        lock(instance);
        thread_exit(instance, file->id, kernel_current->tid);
        unlock(instance);
        wake(instance);
        return 0;
    case BINDER_SET_CONTEXT_MGR: case BINDER_SET_CONTEXT_MGR_EXT: {
        BinderObject manager = {.flags = FLAT_ACCEPTS_FDS};
        if (request == BINDER_SET_CONTEXT_MGR_EXT && guest_copy_in(memory, argument, &manager, sizeof(manager)))
            return -LINUX_EFAULT;
        unsigned domain = file->domain;
        uint32_t uid = binder_uid();
        lock(instance);
        int result = -LINUX_EBUSY;
        if (!binder->managers[domain]) {
            result = -LINUX_EPERM;
            if (!binder->manager_uid_set[domain] || binder->manager_uids[domain] == uid) {
                KernelBinderProc *proc = &binder->procs[file->id - 1];
                proc->pointer = manager.value;
                proc->cookie = manager.cookie;
                proc->object_flags = manager.flags;
                binder->manager_uids[domain] = uid;
                binder->manager_uid_set[domain] = 1;
                binder->managers[domain] = file->id;
                result = 0;
            }
        }
        unlock(instance);
        return result;
    }
    case BINDER_WRITE_READ:
        return write_read(file, memory, argument);
    default:
        return -LINUX_ENOTTY;
    }
}

static int64_t binder_mmap(void *object, const uint64_t args[6], KernelFileMap map, void *context) {
    BinderFile *file = object;
    if (!owned(file) || !file->id || args[5] || !args[1]) return -LINUX_EINVAL;
    if (args[2] & 2u) return -LINUX_EPERM;
    if ((args[3] & 0x0f) != 1 && (args[3] & 0x0f) != 2 && (args[3] & 0x0f) != 3)
        return -LINUX_EINVAL;
    uint64_t page = kernel_current->process->memory->page_size;
    uint64_t size = args[1] > BINDER_MAP_MAX ? BINDER_MAP_MAX : (args[1] + page - 1) & ~(page - 1);
    Instance *instance = file->instance;
    lock(instance);
    if (file->view) {
        unlock(instance);
        return -LINUX_EBUSY;
    }
    int64_t handle = -1;
    int result = host_memory_create(host_memory_capacity(size), &handle);
    if (!result) {
        // POSIX extends the file before mmap. Windows commits through the newly reserved view.
        int needs_view = host_memory_capacity(size) != UINT64_MAX;
        unsigned char *view = needs_view ? host_memory_map(handle, size) : NULL;
        result = needs_view && !view ? -LINUX_ENOMEM : host_memory_grow(handle, view, 0, size);
        if (!result && !view) view = host_memory_map(handle, size);
        if (!result && !view) result = -LINUX_ENOMEM;
        if (!result) {
            uint64_t shared[6] = {args[0], size, args[2], (args[3] & ~(uint64_t)0x0f) | 1, args[4], 0};
            MmSource source = {.host_file = handle, .length = size, .shared_no_write = 1,
                               .forbidden_access = GUEST_WRITE, .mapping_flags = GUEST_DONTFORK};
            int64_t address = map(context, shared, &source);
            if (address >= 0) {
                file->address = (uint64_t)address;
                file->size = size;
                file->backing = handle;
                file->view = view;
                instance->binder->procs[file->id - 1].flags |= PROC_MAPPED;
                unlock(instance);
                return address;
            }
            result = (int)address;
        }
        if (view) host_memory_unmap(view, size);
        host_memory_close(handle);
    }
    unlock(instance);
    return result;
}

static void close_endpoint(Instance *instance, uint32_t id) {
    KernelBinder *binder = instance->binder;
    KernelBinderProc *proc = &binder->procs[id - 1];
    unsigned domain = proc->domain;
    if (binder->managers[domain] == id) binder->managers[domain] = 0;
    for (unsigned i = 0; i < KERNEL_BINDER_EVENTS; ++i)
        if (binder->events[i].proc == id) binder->events[i].proc = 0;
    for (unsigned i = 0; i < KERNEL_BINDER_THREADS; ++i)
        if (binder->threads[i].proc == id) binder->threads[i].proc = 0;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (!tx->state) continue;
        if (tx->to == id) {
            if (tx->from && tx->from != id && !tx->response_to && !tx->one_way && tx->state != TX_REPLIED)
                post(binder, tx->from, tx->from_tid, BR_DEAD_REPLY, 0, 0);
            release_rights(instance, tx);
            tx->state = tx->buffer_live = 0;
        } else if (tx->from == id) {
            if (!tx->one_way && !tx->response_to && tx->state == TX_QUEUED) {
                release_rights(instance, tx);
                tx->state = 0;
            }
            tx->from = 0;
        }
    }
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) {
        KernelBinderRef *ref = &binder->refs[i];
        if (!ref->proc) continue;
        KernelBinderNode *node = &binder->nodes[ref->node - 1];
        if (ref->proc == id) {
            if (node->owner && node->owner != id) {
                post(binder, node->owner, 0, BR_RELEASE, node->pointer, node->cookie);
                post(binder, node->owner, 0, BR_DECREFS, node->pointer, node->cookie);
            }
            ref->proc = 0;
        } else if (node->owner == id && ref->death_requested) {
            post(binder, ref->proc, 0, BR_DEAD_BINDER, ref->death_cookie, 0);
        }
    }
    for (unsigned i = 0; i < KERNEL_BINDER_NODES; ++i)
        if (binder->nodes[i].owner == id) binder->nodes[i].owner = 0;
    *proc = (KernelBinderProc){0};
    atomic_fetch_sub(&binder->active, 1);
    // Dead handles remain dead until the last process that knew them is gone.
    for (unsigned i = 0; i < KERNEL_BINDER_NODES; ++i) {
        KernelBinderNode *node = &binder->nodes[i];
        if (node->owner || !node->pointer) continue;
        unsigned ref;
        for (ref = 0; ref < KERNEL_BINDER_REFS; ++ref)
            if (binder->refs[ref].proc && binder->refs[ref].node == i + 1) break;
        if (ref == KERNEL_BINDER_REFS) *node = (KernelBinderNode){0};
    }
}

void kernel_binder_process_gone(Instance *instance, int32_t pid) {
    if (!instance || !instance->binder || pid <= 0 || !atomic_load(&instance->binder->active)) return;
    lock(instance);
    for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i)
        if (instance->binder->procs[i].pid == pid) close_endpoint(instance, i + 1);
    unlock(instance);
    wake(instance);
}

void kernel_binder_thread_gone(Instance *instance, int32_t pid, int32_t tid) {
    if (!instance || !instance->binder || pid <= 0 || !atomic_load(&instance->binder->active)) return;
    lock(instance);
    for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i)
        if (instance->binder->procs[i].pid == pid) thread_exit(instance, i + 1, tid);
    unlock(instance);
    wake(instance);
}

static int binder_flags(void *object) { return (int)((BinderFile *)object)->flags; }

static int binder_set_flags(void *object, unsigned flags) {
    BinderFile *file = object;
    lock(file->instance);
    file->flags = (file->flags & (KOPEN_ACCMODE | KOPEN_PATH)) | (flags & KOPEN_NONBLOCK);
    unlock(file->instance);
    return 0;
}

static uint32_t binder_poll(void *object) {
    BinderFile *file = object;
    if (!owned(file) || !file->id) return GUEST_EVENT_ERR;
    kernel_wake_arm(file->instance->wake, file->watch.point);
    KernelBinderEvent *event;
    KernelBinderTransaction *tx;
    lock(file->instance);
    ready_work(file, &event, &tx);
    unlock(file->instance);
    return event || tx ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
}

static KernelWaiterQueue *binder_wait_queue(void *object, int for_write) {
    BinderFile *file = object;
    return !for_write && file->watch.point ? &file->watch.queue : NULL;
}

void kernel_binder_stat(unsigned domain, KernelStat *out) {
    uint32_t minor = (uint32_t)(61 + domain);
    *out = (KernelStat){.ino = KERNEL_BINDER_FIRST_INO + domain, .mode = 0020666u, .nlink = 1,
                         .rdev_major = 10, .rdev_minor = minor, .rdev = (10 << 8) | minor, .blksize = 4096};
}

static int binder_fstat(void *object, KernelStat *out) {
    kernel_binder_stat(((BinderFile *)object)->domain, out);
    return 0;
}

static int binder_describe(void *object, char *out, size_t size) {
    const char *name = kernel_binder_names[((BinderFile *)object)->domain];
    size_t length = strlen(name) + 1;
    if (size < 5 + length) return -LINUX_ENAMETOOLONG;
    memcpy(out, "/dev/", 5);
    memcpy(out + 5, name, length);
    return 0;
}

static void binder_close(void *object) {
    BinderFile *file = object;
    if (file->watch.point) kernel_wake_unwatch(file->instance->wake, &file->watch);
    if (file->id) {
        lock(file->instance);
        if (file->instance->binder->procs[file->id - 1].pid == file->pid) close_endpoint(file->instance, file->id);
        unlock(file->instance);
        wake(file->instance);
    }
    if (file->view) {
        host_memory_unmap(file->view, file->size);
        host_memory_close(file->backing);
    }
    free(file);
}

static int binder_after_fork(void *object, int in_child) {
    if (!in_child) return 0;
    // A Binder endpoint and its transaction mapping belong to the opener.
    // A separate host worker closes its copy without touching the parent's endpoint.
    BinderFile *file = object;
    if (owned(file)) return 0;
    file->id = 0;
    return -LINUX_EINVAL;
}

static int binder_snapshot(void *object, struct SnapshotWriter *out) {
    (void)object;
    (void)out;
    return -LINUX_ENOTSUP;
}

static const KernelFileOps binder_ops = {
    .scope = KSCOPE_PROCESS,
    .concurrent = 1,
    .after_fork = binder_after_fork,
    .no_stream_write = 1,
    .ioctl_guest = binder_ioctl,
    .mmap = binder_mmap,
    .poll_mask = binder_poll,
    .wait_queue = binder_wait_queue,
    .get_flags = binder_flags,
    .set_flags = binder_set_flags,
    .stat = binder_fstat,
    .describe = binder_describe,
    .snapshot = binder_snapshot,
    .close = binder_close,
};

int kernel_binder_open(Instance *instance, unsigned domain, unsigned flags, KernelOpened *out) {
    if (!instance || !instance->binder || !instance->wake || !instance->processes ||
        !kernel_current || kernel_current->process->pid <= 0)
        return -LINUX_ENODEV;
    BinderFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->instance = instance;
    file->domain = domain;
    file->pid = kernel_current->process->pid;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_PATH);
    if (!(flags & KOPEN_PATH)) {
        lock(instance);
        for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i) {
            KernelBinderProc *proc = &instance->binder->procs[i];
            if (proc->pid) continue;
            *proc = (KernelBinderProc){.pid = file->pid, .domain = domain};
            file->id = i + 1;
            atomic_fetch_add(&instance->binder->active, 1);
            break;
        }
        unlock(instance);
        if (!file->id) {
            free(file);
            return -LINUX_ENFILE;
        }
        kernel_wake_watch(instance->wake, &file->watch, &instance->binder->changed);
    }
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .metadata = file, .ops = &binder_ops}};
    return 0;
}
