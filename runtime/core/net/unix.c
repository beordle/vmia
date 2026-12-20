// AF_UNIX endpoints in the instance's shared memory (unix.h; refactor/14-unix-sockets.md).

#include "unix.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/instance/object.h"
#include "core/instance/process_table.h"
#include "../guest.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <assert.h>
#include <string.h>

// The transport's records and operations (core/net/transport.h), by the names this file uses.
typedef KernelTransportOp Op;
typedef KernelTransportCursor Cursor;
enum {
    UNIX_UNCONNECTED = KERNEL_TRANSPORT_UNCONNECTED,
    UNIX_LISTENING = KERNEL_TRANSPORT_LISTENING,
    UNIX_CONNECTED = KERNEL_TRANSPORT_CONNECTED,
    UNIX_EMBRYO = KERNEL_TRANSPORT_EMBRYO,
    UNIX_CLOSED = KERNEL_TRANSPORT_CLOSED,
};

enum {
    // Linux's defaults: net.core.wmem_default and rmem_default, wmem_max and rmem_max, the
    // smallest buffers (SOCK_MIN_SNDBUF, SOCK_MIN_RCVBUF), somaxconn and net.unix.max_dgram_qlen.
    UNIX_BUFFER_DEFAULT = 212992,
    UNIX_BUFFER_MAX = 212992,
    UNIX_SNDBUF_MIN = 4608,
    UNIX_RCVBUF_MIN = 2304,
    UNIX_SOMAXCONN = 4096,
    UNIX_DGRAM_QLEN = 10,
    // What a message costs its sender's buffer besides its chunks (an skb's overhead).
    UNIX_MESSAGE_CHARGE = 256,
    // The room a datagram leaves in its sender's buffer (EMSGSIZE beyond).
    UNIX_DGRAM_SLACK = 32,
};

enum { GC_CANDIDATE = 1, GC_ALIVE = 2 };

static void begin(Op *op, KernelUnix *view) { kernel_transport_begin(op, view); }
static void end(Op *op) { kernel_transport_end(op); }
static unsigned index_of(const Op *op, const KernelUnixEndpoint *endpoint) { return kernel_transport_index(op, endpoint); }
static void wake_in(Op *op, const KernelUnixEndpoint *endpoint) { kernel_transport_wake_in(op, endpoint); }
static void wake_out(Op *op, const KernelUnixEndpoint *endpoint) { kernel_transport_wake_out(op, endpoint); }
static void wake_both(Op *op, const KernelUnixEndpoint *endpoint) {
    wake_in(op, endpoint);
    wake_out(op, endpoint);
}
static uint32_t ref_of(const Op *op, const KernelUnixEndpoint *endpoint) { return kernel_transport_ref(op, endpoint); }
static KernelUnixEndpoint *lookup(KernelUnixArea *area, uint32_t ref) { return kernel_transport_lookup(area, ref); }
static KernelUnixEndpoint *live(Op *op, uint32_t ref) { return kernel_transport_open(op, ref); }
static KernelUnixEndpoint *new_endpoint(Op *op, unsigned type) { return kernel_transport_new_endpoint(op, type); }
static void free_endpoint(Op *op, KernelUnixEndpoint *endpoint) { kernel_transport_free_endpoint(op, endpoint); }
static int add_hold(Op *op, KernelUnixEndpoint *endpoint, int32_t pid) { return kernel_transport_add_hold(op, endpoint, pid); }
static void drop_hold(Op *op, KernelUnixEndpoint *endpoint, int32_t pid, uint32_t count) {
    kernel_transport_drop_hold(op, endpoint, pid, count);
}
static void release_later(Op *op, KernelUnixEndpoint *endpoint) { kernel_transport_release_later(op, endpoint); }
static void free_message(Op *op, uint32_t index) { kernel_transport_free_message(op, index); }
static void drop_queue(Op *op, KernelUnixEndpoint *endpoint) { kernel_transport_drop_queue(op, endpoint); }
static void enqueue(Op *op, KernelUnixEndpoint *receiver, uint32_t index) { kernel_transport_enqueue(op, receiver, index); }
static void unlink_head(Op *op, KernelUnixEndpoint *self) { kernel_transport_unlink_head(op, self); }
static size_t append(Op *op, KernelUnixEndpoint *sender, KernelUnixMessage *message, const KernelUnixIovec *vectors,
                     size_t count, Cursor *cursor, size_t size) {
    return kernel_transport_append(op, sender, message, vectors, count, cursor, size);
}
static size_t copy_out(Op *op, KernelUnixMessage *message, size_t skip, const KernelUnixIovec *vectors, size_t count,
                       Cursor *cursor, size_t size, int consume) {
    return kernel_transport_copy_out(op, message, skip, vectors, count, cursor, size, consume);
}
static uint32_t take(uint32_t *free_list, uint32_t *used, uint32_t capacity, uint32_t *(*next)(KernelUnixArea *, uint32_t),
                     KernelUnixArea *area) {
    return kernel_transport_take(free_list, used, capacity, next, area);
}

// ---- Records ------------------------------------------------------------------------------------

static uint32_t *right_next(KernelUnixArea *area, uint32_t index) { return &area->rights[index - 1].next; }

static KernelUnixUser *user_of(KernelUnixArea *area, uint32_t uid, int add) {
    KernelUnixUser *empty = NULL;
    for (unsigned index = 0; index < KERNEL_UNIX_USERS; ++index) {
        KernelUnixUser *user = &area->users[index];
        if (user->inflight && user->uid == uid) return user;
        if (!user->inflight && !empty) empty = user;
    }
    if (!add || !empty) return NULL;
    empty->uid = uid;
    return empty;
}

// ---- Names --------------------------------------------------------------------------------------

static uint32_t name_hash(const KernelUnixName *name) {
    uint32_t hash = 2166136261u;
    if (name->kind == KERNEL_UNIX_NAME_PATH) {
        // The keys' bytes from the lowest: what reading them in memory gives on a little-endian host.
        const uint64_t keys[2] = {name->device, name->inode};
        for (size_t index = 0; index < 16; ++index)
            hash = (hash ^ (uint8_t)(keys[index / 8] >> (8 * (index % 8)))) * 16777619u;
    } else {
        for (unsigned index = 0; index < name->length; ++index) hash = (hash ^ (unsigned char)name->bytes[index]) * 16777619u;
    }
    return hash % KERNEL_UNIX_NAME_BUCKETS;
}

static int same_name(const KernelUnixName *a, const KernelUnixName *b) {
    if (a->kind != b->kind) return 0;
    if (a->kind == KERNEL_UNIX_NAME_PATH) return a->device == b->device && a->inode == b->inode;
    return a->length == b->length && !memcmp(a->bytes, b->bytes, a->length);
}

static KernelUnixEndpoint *find_name(Op *op, const KernelUnixName *name, unsigned type) {
    for (uint32_t index = op->area->names[name_hash(name)]; index;) {
        KernelUnixEndpoint *endpoint = &op->area->endpoints[index - 1];
        // Abstract names are scoped by socket type. A pathname identifies a filesystem inode.
        if (same_name(&endpoint->name, name) &&
            (name->kind != KERNEL_UNIX_NAME_ABSTRACT || endpoint->type == type)) return endpoint;
        index = endpoint->name_next;
    }
    return NULL;
}

// A name is set once and stays (remove_name); the kind goes last, so that a receive on the data
// path, which reads its sender's name without the sender's lock (sender_name), sees all of it.
static void enter_name(Op *op, KernelUnixEndpoint *endpoint, const KernelUnixName *name) {
    endpoint->name = *name;
    endpoint->name.kind = KERNEL_UNIX_NAME_NONE;
    __atomic_store_n(&endpoint->name.kind, name->kind, __ATOMIC_RELEASE);
    uint32_t *bucket = &op->area->names[name_hash(name)];
    endpoint->name_next = *bucket;
    *bucket = index_of(op, endpoint) + 1;
}

// The name stays (getsockname of a closed socket, recvfrom of its messages); only the index forgets it.
static void remove_name(Op *op, KernelUnixEndpoint *endpoint) {
    if (endpoint->name.kind == KERNEL_UNIX_NAME_NONE) return;
    uint32_t self = index_of(op, endpoint) + 1;
    for (uint32_t *link = &op->area->names[name_hash(&endpoint->name)]; *link;
         link = &op->area->endpoints[*link - 1].name_next) {
        if (*link == self) {
            *link = endpoint->name_next;
            break;
        }
    }
    endpoint->name_next = 0;
}

// A five-hex-digit abstract name, as Linux's unix_autobind.
static int autobind(Op *op, KernelUnixEndpoint *endpoint) {
    if (endpoint->name.kind != KERNEL_UNIX_NAME_NONE) return 0;
    for (uint32_t tries = 0; tries <= 0xfffff; ++tries) {
        uint32_t number = op->area->autobind = (op->area->autobind + 1) & 0xfffff;
        KernelUnixName name = {.kind = KERNEL_UNIX_NAME_ABSTRACT, .length = 6};
        static const char digits[] = "0123456789abcdef";
        for (int digit = 0; digit < 5; ++digit) name.bytes[5 - digit] = digits[(number >> (4 * digit)) & 15];
        if (!find_name(op, &name, endpoint->type)) {
            enter_name(op, endpoint, &name);
            return 0;
        }
    }
    return -LINUX_ENOSPC;
}

// ---- Messages -----------------------------------------------------------------------------------

// A right that carries an open file description (KernelUnixRight.description).
static int description_right(const KernelUnixRight *right) {
    return right->kind != KERNEL_UNIX_RIGHT_ENDPOINT && kernel_object_valid(right->description);
}

// A broker handle carrying an INET description also owns its transport endpoint.
// Dropping the last queued reference must wake the peer just like closing the last fd.
static unsigned retired_kinds(const KernelUnixRight *right) {
    unsigned mask = 1u << right->kind;
    if (right->kind == KERNEL_UNIX_RIGHT_HANDLE && right->inet) mask |= 1u << KERNEL_UNIX_RIGHT_SOCKET;
    return mask;
}

static void drop_description_right(Op *op, const KernelUnixRight *right) {
    if (kernel_object_inflight_drop(op->view->objects, right->description))
        op->retired_rights |= retired_kinds(right);
}

static void drop_right(Op *op, uint32_t index) {
    KernelUnixArea *area = op->area;
    KernelUnixRightRecord *record = &area->rights[index - 1];
    KernelUnixUser *user = user_of(area, record->uid, 0);
    if (user && user->inflight) --user->inflight;
    if (record->right.kind == KERNEL_UNIX_RIGHT_ENDPOINT) {
        KernelUnixEndpoint *target = lookup(area, record->right.endpoint);
        if (target && target->inflight) {
            --target->inflight;
            --area->endpoint_rights;
            release_later(op, target);
        }
        record->next = area->free_right;
        area->free_right = index;
    } else {
        if (description_right(&record->right)) drop_description_right(op, &record->right);
        if (record->right.kind == KERNEL_UNIX_RIGHT_HANDLE ||
            record->right.kind == KERNEL_UNIX_RIGHT_LOCAL_DESC) { // the hold goes once the lock is released (end)
            record->next = area->release;
            area->release = index;
        } else {
            record->next = area->free_right;
            area->free_right = index;
        }
    }
}

void kernel_unix_message_freed(Op *op, KernelUnixMessage *message) {
    KernelUnixArea *area = op->area;
    for (uint32_t right = message->rights; right;) {
        uint32_t next = area->rights[right - 1].next;
        drop_right(op, right);
        right = next;
    }
    message->rights = 0;
    message->right_count = 0;
}

static const KernelUnixCredentials missing_message_credentials = {0, 65534, 65534};

static int same_message_credentials(const KernelUnixMessage *message, const KernelUnixCredentials *credentials) {
    if (!credentials) return !message->has_credentials;
    return message->has_credentials && message->credentials.pid == credentials->pid &&
           message->credentials.uid == credentials->uid && message->credentials.gid == credentials->gid;
}

// ---- Releasing ----------------------------------------------------------------------------------

// The last reference to `endpoint` went (the transport's release, as Linux's unix_release_sock):
// its name leaves the index, and endpoints in flight may be collectable now.
void kernel_unix_endpoint_released(Op *op, KernelUnixEndpoint *endpoint) {
    remove_name(op, endpoint);
    op->retired_rights |= 1u << KERNEL_UNIX_RIGHT_ENDPOINT;
    if (op->area->endpoint_rights) op->collect = 1;
}

// ---- Collecting cycles of files in flight (Linux's unix_gc) ------------------------------------

typedef void (*RightVisitor)(Op *op, KernelUnixEndpoint *target, uint16_t *stack, unsigned *depth);

// Every endpoint right in the queues of `endpoint`, its own and its embryos'.
static void each_right(Op *op, KernelUnixEndpoint *endpoint, RightVisitor visit, uint16_t *stack, unsigned *depth) {
    KernelUnixArea *area = op->area;
    for (KernelUnixEndpoint *queue = endpoint; queue;) {
        kernel_transport_grab(op, queue); // a peer's data path may be adding to it
        for (uint32_t message = queue->head; message; message = area->messages[message - 1].next) {
            for (uint32_t right = area->messages[message - 1].rights; right; right = area->rights[right - 1].next) {
                const KernelUnixRight *value = &area->rights[right - 1].right;
                if (value->kind != KERNEL_UNIX_RIGHT_ENDPOINT) continue;
                KernelUnixEndpoint *target = lookup(area, value->endpoint);
                if (target) visit(op, target, stack, depth);
            }
        }
        uint32_t next = queue == endpoint ? endpoint->accept_head : queue->next_embryo;
        queue = next ? &area->endpoints[next - 1] : NULL;
    }
}

static void count_inner(Op *op, KernelUnixEndpoint *target, uint16_t *stack, unsigned *depth) {
    (void)op, (void)stack, (void)depth;
    if (target->gc & GC_CANDIDATE) --target->gc_count;
}

static void mark_alive(Op *op, KernelUnixEndpoint *target, uint16_t *stack, unsigned *depth) {
    if ((target->gc & GC_CANDIDATE) && !(target->gc & GC_ALIVE)) {
        target->gc |= GC_ALIVE;
        stack[(*depth)++] = (uint16_t)index_of(op, target);
    }
}

// Endpoints that only files in flight refer to, all of them in the queues of such endpoints, are
// unreachable: their queues are emptied, which lets go of the files, and they close.
void kernel_unix_collect(Op *op) {
    KernelUnixArea *area = op->area;
    op->collect = 0;
    uint16_t stack[KERNEL_UNIX_ENDPOINTS];
    unsigned depth = 0, candidates = 0;
    for (uint32_t index = 0; index < area->endpoints_used; ++index) {
        KernelUnixEndpoint *endpoint = &area->endpoints[index];
        endpoint->gc = 0;
        if (!endpoint->type || endpoint->state == UNIX_CLOSED || endpoint->holders || endpoint->queued ||
            !endpoint->inflight)
            continue;
        endpoint->gc = GC_CANDIDATE;
        endpoint->gc_count = endpoint->inflight;
        ++candidates;
    }
    if (!candidates) return;
    for (uint32_t index = 0; index < area->endpoints_used; ++index)
        if (area->endpoints[index].gc & GC_CANDIDATE) each_right(op, &area->endpoints[index], count_inner, stack, &depth);
    for (uint32_t index = 0; index < area->endpoints_used; ++index) {
        KernelUnixEndpoint *endpoint = &area->endpoints[index];
        if ((endpoint->gc & GC_CANDIDATE) && endpoint->gc_count && !(endpoint->gc & GC_ALIVE)) {
            endpoint->gc |= GC_ALIVE;
            stack[depth++] = (uint16_t)index;
        }
    }
    while (depth) each_right(op, &area->endpoints[stack[--depth]], mark_alive, stack, &depth);
    for (uint32_t index = 0; index < area->endpoints_used; ++index) {
        KernelUnixEndpoint *endpoint = &area->endpoints[index];
        if (endpoint->gc != GC_CANDIDATE) continue;
        endpoint->gc = 0;
        drop_queue(op, endpoint);
        for (uint32_t embryo = endpoint->accept_head; embryo; embryo = area->endpoints[embryo - 1].next_embryo)
            drop_queue(op, &area->endpoints[embryo - 1]);
    }
    for (uint32_t index = 0; index < area->endpoints_used; ++index) area->endpoints[index].gc = 0;
    kernel_transport_finish_closing(op);
}

// ---- Setting up ---------------------------------------------------------------------------------

void kernel_unix_credentials(KernelUnixCredentials *out, int real) {
    KernelTask *task = kernel_current;
    const KernelCredentials *cred = kernel_cred_current();
    out->pid = task && task->process ? task->process->pid : 0;
    out->uid = real ? cred->uid : cred->euid;
    out->gid = real ? cred->gid : cred->egid;
}

int kernel_unix_credentials_allowed(const KernelUnixCredentials *given) {
    KernelTask *task = kernel_current;
    const KernelCredentials *cred = kernel_cred_current();
    int32_t pid = task && task->process ? task->process->pid : 0;
    if (given->pid != pid && !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
    if (given->uid != cred->uid && given->uid != cred->euid && given->uid != cred->suid &&
        !kernel_cred_capable(cred, KERNEL_CAP_SETUID))
        return -LINUX_EPERM;
    if (given->gid != cred->gid && given->gid != cred->egid && given->gid != cred->sgid &&
        !kernel_cred_capable(cred, KERNEL_CAP_SETGID))
        return -LINUX_EPERM;
    // The pid must name a task, as Linux's __scm_send asks (find_get_pid): one reaped is gone.
    KernelProcessTable *table = task && task->process ? kernel_cred_table(task->process) : NULL;
    if (given->pid != pid && table && !kernel_ptable_task_exists(table, task->tid, given->pid))
        return -LINUX_ESRCH;
    return 0;
}

static int valid_type(unsigned type) {
    return type == KERNEL_UNIX_STREAM || type == KERNEL_UNIX_DGRAM || type == KERNEL_UNIX_SEQPACKET;
}

int kernel_unix_open(KernelUnix *view, unsigned type, uint32_t *ref) {
    if (!valid_type(type)) return -LINUX_ESOCKTNOSUPPORT;
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = new_endpoint(&op, type);
    int error = endpoint ? add_hold(&op, endpoint, view->table->self) : -LINUX_ENFILE;
    if (endpoint && error) free_endpoint(&op, endpoint);
    if (!error) *ref = ref_of(&op, endpoint);
    end(&op);
    return error;
}

int kernel_unix_pair(KernelUnix *view, unsigned type, const KernelUnixCredentials *credentials, uint32_t refs[2]) {
    if (!valid_type(type)) return -LINUX_ESOCKTNOSUPPORT;
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *ends[2] = {new_endpoint(&op, type), NULL};
    if (ends[0]) ends[1] = new_endpoint(&op, type);
    int error = ends[1] ? 0 : -LINUX_ENFILE;
    if (!error && !(error = add_hold(&op, ends[0], view->table->self))) {
        if ((error = add_hold(&op, ends[1], view->table->self))) drop_hold(&op, ends[0], view->table->self, 0);
    }
    if (error) {
        op.closing_count = 0;
        for (int side = 0; side < 2; ++side)
            if (ends[side]) free_endpoint(&op, ends[side]);
    } else {
        for (int side = 0; side < 2; ++side) {
            KernelUnixEndpoint *end_point = ends[side], *other = ends[!side];
            end_point->state = UNIX_CONNECTED;
            end_point->peer = ref_of(&op, other);
            end_point->credentials = *credentials;
            end_point->peer_credentials = *credentials;
            end_point->peercred = 1;
            refs[side] = ref_of(&op, end_point);
        }
    }
    end(&op);
    return error;
}

// ---- Names and connections ----------------------------------------------------------------------

int kernel_unix_bind(KernelUnix *view, uint32_t ref, const KernelUnixName *name) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = live(&op, ref);
    int error = !endpoint ? -LINUX_EBADF : endpoint->name.kind != KERNEL_UNIX_NAME_NONE ? -LINUX_EINVAL : 0;
    if (!error) {
        if (name->kind == KERNEL_UNIX_NAME_NONE) error = autobind(&op, endpoint);
        else if (find_name(&op, name, endpoint->type)) error = -LINUX_EADDRINUSE;
        else enter_name(&op, endpoint, name);
    }
    end(&op);
    return error;
}

int kernel_unix_listen(KernelUnix *view, uint32_t ref, int backlog, const KernelUnixCredentials *credentials) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = live(&op, ref);
    int error = 0;
    if (!endpoint) error = -LINUX_EBADF;
    else if (endpoint->type == KERNEL_UNIX_DGRAM) error = -LINUX_EOPNOTSUPP;
    else if (endpoint->state != UNIX_UNCONNECTED && endpoint->state != UNIX_LISTENING) error = -LINUX_EINVAL;
    else if (endpoint->name.kind == KERNEL_UNIX_NAME_NONE) error = -LINUX_EINVAL;
    if (!error) {
        if ((unsigned)backlog > UNIX_SOMAXCONN) backlog = UNIX_SOMAXCONN;
        if ((uint32_t)backlog > endpoint->backlog) wake_out(&op, endpoint); // waiting connectors may find room
        endpoint->backlog = (uint32_t)backlog;
        endpoint->state = UNIX_LISTENING;
        endpoint->credentials = *credentials;
        endpoint->peer_credentials = *credentials; // Linux's init_peercred
        endpoint->peercred = 1;
    }
    end(&op);
    return error;
}

int kernel_unix_connect(KernelUnix *view, uint32_t ref, const KernelUnixName *name,
                        const KernelUnixCredentials *credentials, uint32_t *wait) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref), *other = NULL;
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else if (!name) { // AF_UNSPEC
        if (self->type == KERNEL_UNIX_DGRAM) {
            self->peer = 0;
            self->state = UNIX_UNCONNECTED;
        } else error = -LINUX_EINVAL;
    } else if (self->type != KERNEL_UNIX_DGRAM && self->state == UNIX_CONNECTED) error = -LINUX_EISCONN;
    else if (self->state == UNIX_LISTENING) error = -LINUX_EINVAL;
    else if (!(other = find_name(&op, name, self->type)) || other->state == UNIX_CLOSED) error = -LINUX_ECONNREFUSED;
    else if (other->type != self->type) error = -LINUX_EPROTOTYPE;
    if (!error && name && self->passcred) error = autobind(&op, self);
    if (!error && name && self->type == KERNEL_UNIX_DGRAM) {
        self->peer = ref_of(&op, other);
        self->state = UNIX_CONNECTED;
        self->credentials = *credentials;
    } else if (!error && name) {
        if (other->state != UNIX_LISTENING) error = -LINUX_ECONNREFUSED;
        else if (other->accept_count > other->backlog) {
            *wait = ref_of(&op, other);
            error = -LINUX_EAGAIN;
        }
        KernelUnixEndpoint *embryo = error ? NULL : new_endpoint(&op, self->type);
        if (!error && !embryo) error = -LINUX_ENOBUFS;
        if (!error) {
            embryo->state = UNIX_EMBRYO;
            embryo->queued = 1;
            embryo->listener = ref_of(&op, other);
            embryo->peer = ref_of(&op, self);
            embryo->peer_credentials = *credentials;
            embryo->peercred = 1;
            embryo->credentials = other->credentials;
            embryo->passcred = other->passcred;
            embryo->sndbuf = other->sndbuf;
            embryo->rcvbuf = other->rcvbuf;
            embryo->name = other->name; // getsockname of the accepted socket; it is not in the index
            embryo->name_next = 0;
            uint32_t index = index_of(&op, embryo) + 1;
            if (other->accept_tail) op.area->endpoints[other->accept_tail - 1].next_embryo = index;
            else other->accept_head = index;
            other->accept_tail = index;
            ++other->accept_count;
            self->state = UNIX_CONNECTED;
            self->peer = ref_of(&op, embryo);
            self->peer_credentials = other->credentials;
            self->peercred = 1;
            self->credentials = *credentials;
            wake_in(&op, other);
            kernel_transport_signal(&op, other, KERNEL_POLL_IN, 0); // the listener's sk_data_ready
            wake_out(&op, self);
        }
    }
    end(&op);
    return error;
}

int kernel_unix_accept(KernelUnix *view, uint32_t ref, uint32_t *accepted) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *listener = live(&op, ref);
    int error = 0;
    if (!listener) error = -LINUX_EBADF;
    else if (listener->type == KERNEL_UNIX_DGRAM) error = -LINUX_EOPNOTSUPP;
    else if (listener->state != UNIX_LISTENING) error = -LINUX_EINVAL;
    else if (!listener->accept_head) error = -LINUX_EAGAIN;
    if (!error) {
        KernelUnixEndpoint *embryo = &op.area->endpoints[listener->accept_head - 1];
        kernel_transport_grab(&op, embryo); // its client's data path checks its state
        if (!(error = add_hold(&op, embryo, view->table->self))) {
            listener->accept_head = embryo->next_embryo;
            if (!listener->accept_head) listener->accept_tail = 0;
            --listener->accept_count;
            embryo->next_embryo = 0;
            embryo->queued = 0;
            embryo->listener = 0;
            embryo->state = UNIX_CONNECTED;
            *accepted = ref_of(&op, embryo);
            wake_out(&op, listener);
        }
    }
    end(&op);
    return error;
}

int kernel_unix_shutdown(KernelUnix *view, uint32_t ref, int how) {
    if (how < 0 || how > 2) return -LINUX_EINVAL;
    unsigned mode = (unsigned)how + 1; // SHUT_RD, SHUT_WR, SHUT_RDWR as Linux's bits
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int error = self ? 0 : -LINUX_EBADF;
    if (self) {
        self->shutdown |= (uint8_t)mode;
        wake_both(&op, self);
        KernelUnixEndpoint *peer = live(&op, self->peer);
        if (peer && self->type != KERNEL_UNIX_DGRAM) {
            unsigned peer_mode = (mode & KERNEL_UNIX_SHUT_RD ? KERNEL_UNIX_SHUT_WR : 0) |
                                 (mode & KERNEL_UNIX_SHUT_WR ? KERNEL_UNIX_SHUT_RD : 0);
            peer->shutdown |= (uint8_t)peer_mode;
            wake_both(&op, peer);
            // unix_shutdown's: a hang-up for one shut both ways, else readable (its end of file).
            if (peer->shutdown == KERNEL_UNIX_SHUT_BOTH) kernel_transport_signal(&op, peer, KERNEL_POLL_HUP, 0);
            else if (peer_mode & KERNEL_UNIX_SHUT_RD) kernel_transport_signal(&op, peer, KERNEL_POLL_IN, 0);
        }
    }
    end(&op);
    return error;
}

int kernel_unix_name(KernelUnix *view, uint32_t ref, int peer, KernelUnixName *out) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int error = self ? 0 : -LINUX_EBADF;
    if (self && peer) {
        KernelUnixEndpoint *other = self->state == UNIX_CONNECTED ? lookup(op.area, self->peer) : NULL;
        if (!other) error = -LINUX_ENOTCONN;
        else *out = other->name;
    } else if (self) {
        *out = self->name;
    }
    end(&op);
    return error;
}

int kernel_unix_peer_credentials(KernelUnix *view, uint32_t ref, KernelUnixCredentials *out) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int error = self ? 0 : -LINUX_EBADF;
    if (self) {
        // SO_PEERCRED has an unset identity until a listen, connection, or socketpair captures it.
        *out = self->peercred ? self->peer_credentials : (KernelUnixCredentials){.uid = UINT32_MAX, .gid = UINT32_MAX};
    }
    end(&op);
    return error;
}

// ---- Readiness and options ----------------------------------------------------------------------

static int writable(const KernelUnixEndpoint *endpoint) {
    return endpoint->state != UNIX_LISTENING && (uint64_t)kernel_transport_sent(endpoint) * 4 <= endpoint->sndbuf;
}

uint32_t kernel_unix_ready(KernelUnixArea *area, const KernelUnixEndpoint *self) {
    uint32_t mask = 0;
    if (self->error) mask |= GUEST_EVENT_ERR;
    if (self->shutdown == KERNEL_UNIX_SHUT_BOTH) mask |= GUEST_EVENT_HUP;
    if (self->shutdown & KERNEL_UNIX_SHUT_RD) mask |= GUEST_EVENT_RDHUP | GUEST_EVENT_IN;
    if (self->head || self->accept_head) mask |= GUEST_EVENT_IN;
    int ready_out = writable(self);
    if (self->type == KERNEL_UNIX_STREAM) {
        if (self->state == UNIX_UNCONNECTED) mask |= GUEST_EVENT_HUP;
    } else {
        if (self->type == KERNEL_UNIX_SEQPACKET && self->state == UNIX_UNCONNECTED) mask |= GUEST_EVENT_HUP;
        const KernelUnixEndpoint *peer = ready_out ? lookup(area, self->peer) : NULL;
        if (peer && peer->state != UNIX_CLOSED && peer->peer != kernel_transport_ref(&(Op){.area = area}, self) &&
            peer->queue_count > UNIX_DGRAM_QLEN)
            ready_out = 0;
    }
    if (ready_out) mask |= GUEST_EVENT_OUT;
    return mask;
}

int kernel_unix_poll_state(KernelUnix *view, uint32_t ref, uint32_t *ready,
                           uint32_t *read_generation, uint32_t *write_generation) {
    return kernel_transport_poll_state(view, ref, ready, read_generation, write_generation);
}

uint32_t kernel_unix_poll(KernelUnix *view, uint32_t ref) {
    uint32_t ready;
    kernel_unix_poll_state(view, ref, &ready, NULL, NULL);
    return ready;
}

int kernel_unix_get_option(KernelUnix *view, uint32_t ref, unsigned option, int64_t *value) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int error = self ? 0 : -LINUX_EBADF;
    if (self) {
        switch (option) {
        case KERNEL_UNIX_OPTION_SNDBUF: *value = self->sndbuf; break;
        case KERNEL_UNIX_OPTION_RCVBUF: *value = self->rcvbuf; break;
        case KERNEL_UNIX_OPTION_PASSCRED: *value = self->passcred; break;
        case KERNEL_UNIX_OPTION_ERROR:
            *value = self->error;
            self->error = 0;
            break;
        case KERNEL_UNIX_OPTION_ACCEPTCONN: *value = self->state == UNIX_LISTENING; break;
        case KERNEL_UNIX_OPTION_RCVLOWAT: *value = self->receive_low_water ? self->receive_low_water : 1; break;
        case KERNEL_UNIX_OPTION_OUTQ: *value = self->sent; break;
        case KERNEL_UNIX_OPTION_INQ:
            if (self->state == UNIX_LISTENING) error = -LINUX_EINVAL;
            else if (self->type != KERNEL_UNIX_DGRAM) *value = self->queue_bytes;
            else *value = self->head ? op.area->messages[self->head - 1].length : 0;
            break;
        default: error = -LINUX_ENOPROTOOPT;
        }
    }
    end(&op);
    return error;
}

int kernel_unix_set_option(KernelUnix *view, uint32_t ref, unsigned option, int64_t value) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int error = self ? 0 : -LINUX_EBADF;
    if (self) {
        int buffer = option == KERNEL_UNIX_OPTION_SNDBUF || option == KERNEL_UNIX_OPTION_RCVBUF;
        int forced = option == KERNEL_UNIX_OPTION_SNDBUF_FORCE || option == KERNEL_UNIX_OPTION_RCVBUF_FORCE;
        if (value < 0) value = 0;
        if (buffer && value > UNIX_BUFFER_MAX) value = UNIX_BUFFER_MAX; // net.core.wmem_max and rmem_max
        if (forced && value > INT32_MAX / 2) value = INT32_MAX / 2;
        switch (option) {
        case KERNEL_UNIX_OPTION_SNDBUF: case KERNEL_UNIX_OPTION_SNDBUF_FORCE:
            self->sndbuf = (uint32_t)value * 2 < UNIX_SNDBUF_MIN ? UNIX_SNDBUF_MIN : (uint32_t)value * 2;
            wake_out(&op, self);
            break;
        case KERNEL_UNIX_OPTION_RCVBUF: case KERNEL_UNIX_OPTION_RCVBUF_FORCE:
            self->rcvbuf = (uint32_t)value * 2 < UNIX_RCVBUF_MIN ? UNIX_RCVBUF_MIN : (uint32_t)value * 2;
            break;
        case KERNEL_UNIX_OPTION_PASSCRED: self->passcred = value != 0; break;
        case KERNEL_UNIX_OPTION_RCVLOWAT: self->receive_low_water = (int32_t)value; break;
        case KERNEL_UNIX_OPTION_ERROR: self->error = (int)value; break;
        default: error = -LINUX_ENOPROTOOPT;
        }
    }
    end(&op);
    return error;
}

int kernel_unix_sock_flag(KernelUnix *view, uint32_t ref, unsigned option, int value) {
    assert(option < 16 && (KERNEL_UNIX_SOCK_FLAGS & (1u << option)));
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int result = -LINUX_EBADF;
    if (self) {
        uint16_t bit = (uint16_t)(1u << option);
        result = (self->sock_flags & bit) != 0;
        if (value >= 0) self->sock_flags = value ? self->sock_flags | bit : self->sock_flags & (uint16_t)~bit;
    }
    end(&op);
    return result;
}

int kernel_unix_timeout(KernelUnix *view, uint32_t ref, int writing, const KernelTimeval *replacement,
                        KernelTimeval *previous) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    if (self) {
        KernelTimeval *timeout = writing ? &self->send_timeout : &self->receive_timeout;
        if (previous) *previous = *timeout;
        if (replacement) *timeout = *replacement;
    }
    end(&op);
    return self ? 0 : -LINUX_EBADF;
}

int kernel_unix_linger(KernelUnix *view, uint32_t ref, const KernelSocketLinger *replacement,
                       KernelSocketLinger *previous) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    if (self) {
        if (previous) *previous = self->linger;
        if (replacement) self->linger = kernel_socket_linger_set(self->linger, *replacement);
    }
    end(&op);
    return self ? 0 : -LINUX_EBADF;
}

// ---- Sending ------------------------------------------------------------------------------------

// Puts the rights on `message`, charged to their sender's user. 0, or an error with nothing taken.
static int attach_rights(Op *op, KernelUnixMessage *message, const KernelUnixRight *rights, unsigned count,
                         uint32_t sender_uid, unsigned limit) {
    if (!count) return 0;
    KernelUnixArea *area = op->area;
    KernelUnixUser *user = user_of(area, sender_uid, 1);
    if (!user) return -LINUX_ETOOMANYREFS;
    if (sender_uid && user->inflight + count > limit) return -LINUX_ETOOMANYREFS;
    for (unsigned index = 0; index < count; ++index) {
        if (rights[index].kind == KERNEL_UNIX_RIGHT_ENDPOINT && !live(op, rights[index].endpoint)) return -LINUX_EBADF;
    }
    uint32_t first = 0, *link = &first;
    for (unsigned index = 0; index < count; ++index) {
        uint32_t record = take(&area->free_right, &area->rights_used, KERNEL_UNIX_RIGHTS, right_next, area);
        int error = record ? 0 : -LINUX_ENOBUFS;
        if (!error && description_right(&rights[index]))
            error = kernel_object_inflight_take(op->view->objects, rights[index].description);
        if (error) {
            if (record) {
                area->rights[record - 1].next = area->free_right;
                area->free_right = record;
            }
            for (uint32_t taken = first; taken;) {
                KernelUnixRightRecord *held = &area->rights[taken - 1];
                uint32_t next = held->next;
                if (description_right(&held->right)) drop_description_right(op, &held->right);
                held->next = area->free_right;
                area->free_right = taken;
                taken = next;
            }
            return error;
        }
        area->rights[record - 1] = (KernelUnixRightRecord){.uid = sender_uid, .right = rights[index]};
        *link = record;
        link = &area->rights[record - 1].next;
    }
    for (unsigned index = 0; index < count; ++index) {
        if (rights[index].kind != KERNEL_UNIX_RIGHT_ENDPOINT) continue;
        ++live(op, rights[index].endpoint)->inflight;
        ++area->endpoint_rights;
    }
    user->inflight += count;
    message->rights = first;
    message->right_count = count;
    return 0;
}

static KernelUnixMessage *new_message(Op *op, KernelUnixEndpoint *sender, const KernelUnixCredentials *credentials,
                                      uint32_t *index_out) {
    KernelUnixMessage *message = kernel_transport_new_message(op, sender, index_out);
    if (message && credentials) {
        message->credentials = *credentials;
        message->has_credentials = 1;
    }
    return message;
}

// The receiver of a datagram or seqpacket send, and whether it may take it now.
static int datagram_target(Op *op, KernelUnixEndpoint *self, const KernelUnixName *to, KernelUnixEndpoint **out,
                           uint32_t *wait) {
    KernelUnixEndpoint *other;
    if (self->type == KERNEL_UNIX_SEQPACKET) {
        if (self->state != UNIX_CONNECTED) return -LINUX_ENOTCONN;
        if (self->shutdown & KERNEL_UNIX_SHUT_WR) return -LINUX_EPIPE;
        other = live(op, self->peer);
        if (!other || other->peer != ref_of(op, self) || (other->shutdown & KERNEL_UNIX_SHUT_RD)) return -LINUX_EPIPE;
    } else if (to) {
        other = find_name(op, to, self->type);
        if (!other || other->state == UNIX_CLOSED) return -LINUX_ECONNREFUSED;
        if (other->type != self->type) return -LINUX_EPROTOTYPE;
    } else {
        if (!self->peer) return -LINUX_ENOTCONN;
        other = live(op, self->peer);
        if (!other) { // the peer is gone: the socket is disconnected, as Linux's
            self->peer = 0;
            self->state = UNIX_UNCONNECTED;
            return -LINUX_ECONNREFUSED;
        }
    }
    if (self->type == KERNEL_UNIX_DGRAM) {
        if (other->peer && other->peer != ref_of(op, self)) return -LINUX_EPERM;
        if (other->shutdown & KERNEL_UNIX_SHUT_RD) return -LINUX_EPIPE;
        if (self->shutdown & KERNEL_UNIX_SHUT_WR) return -LINUX_EPIPE;
    }
    // A receiver that is not connected back takes at most max_dgram_qlen messages.
    if (other->peer != ref_of(op, self) && other->queue_count > UNIX_DGRAM_QLEN) {
        *wait = ref_of(op, other);
        return -LINUX_EAGAIN;
    }
    *out = other;
    return 0;
}

// Takes the rights off `message` again, uncounted, without letting go of them: a send that failed
// leaves its files to the caller.
static void detach_rights(Op *op, KernelUnixMessage *message) {
    KernelUnixArea *area = op->area;
    for (uint32_t right = message->rights; right;) {
        KernelUnixRightRecord *record = &area->rights[right - 1];
        uint32_t next = record->next;
        KernelUnixUser *user = user_of(area, record->uid, 0);
        if (user && user->inflight) --user->inflight;
        if (record->right.kind == KERNEL_UNIX_RIGHT_ENDPOINT) {
            KernelUnixEndpoint *target = lookup(area, record->right.endpoint);
            if (target && target->inflight) --target->inflight;
            --area->endpoint_rights;
        } else if (description_right(&record->right)) {
            drop_description_right(op, &record->right);
        }
        record->next = area->free_right;
        area->free_right = right;
        right = next;
    }
    message->rights = 0;
    message->right_count = 0;
}

static const KernelUnixCredentials *capture_credentials(int sender_passcred, const KernelUnixEndpoint *receiver,
                                                        const KernelUnixSendIdentity *identity) {
    if (identity->claimed) return identity->claimed;
    // Before accept the peer has a queue but no socket description on which to enable SO_PASSCRED.
    return sender_passcred || receiver->passcred || receiver->state == UNIX_EMBRYO ? &identity->sender : NULL;
}

// The bytes of a stream's send into its peer's queue, with `ref`'s lock or the area's (a data path
// holds the peer's alone): up to `size` of them.
static int64_t stream_put(Op *op, KernelUnixEndpoint *self, uint32_t ref, KernelUnixEndpoint *peer,
                          const KernelUnixCredentials *credentials, const KernelUnixIovec *vectors, size_t count,
                          size_t size, const KernelUnixRight *rights, unsigned right_count, uint32_t uid,
                          unsigned limit) {
    Cursor cursor = {0, 0};
    // A send without files continues the receiver's last message when that is the caller's, has
    // the same credentials and no files: a stream reader merges such messages anyway.
    uint32_t index = peer->tail;
    KernelUnixMessage *message = index ? &op->area->messages[index - 1] : NULL;
    if (message && !right_count && message->sender == ref && !message->rights &&
        same_message_credentials(message, credentials)) {
        size_t done = append(op, self, message, vectors, count, &cursor, size);
        if (!done) return -LINUX_ENOBUFS;
        peer->queue_bytes += (uint32_t)done;
        wake_in(op, peer);
        return (int64_t)done;
    }
    if (!(message = new_message(op, self, credentials, &index))) return -LINUX_ENOBUFS;
    int error = attach_rights(op, message, rights, right_count, uid, limit);
    size_t done = error ? 0 : append(op, self, message, vectors, count, &cursor, size);
    if (!done) {
        detach_rights(op, message);
        free_message(op, index);
        return error ? error : -LINUX_ENOBUFS;
    }
    enqueue(op, peer, index);
    return (int64_t)done;
}

// What fits of `total` in a sender's buffer that is charged `sent`, or 0 when it is full.
static size_t stream_room(const KernelUnixEndpoint *self, size_t total) {
    uint32_t sent = kernel_transport_sent(self);
    if (sent >= self->sndbuf) return 0;
    size_t room = self->sndbuf - sent;
    return total < room ? total : room;
}

// A stream's send: as much of `total` as the sender's buffer has room for.
static int64_t stream_send(Op *op, KernelUnixEndpoint *self, const KernelUnixName *to, const KernelUnixIovec *vectors,
                           size_t count, size_t total, const KernelUnixRight *rights, unsigned right_count,
                           const KernelUnixSendIdentity *identity, unsigned limit) {
    uint32_t ref = ref_of(op, self);
    KernelUnixEndpoint *peer = live(op, self->peer);
    if (to) return self->state == UNIX_CONNECTED ? -LINUX_EISCONN : -LINUX_EOPNOTSUPP;
    if (self->state != UNIX_CONNECTED) return -LINUX_ENOTCONN;
    if ((self->shutdown & KERNEL_UNIX_SHUT_WR) || !peer || peer->peer != ref || (peer->shutdown & KERNEL_UNIX_SHUT_RD))
        return -LINUX_EPIPE;
    if (!total) return 0;
    size_t size = stream_room(self, total);
    if (!size) return -LINUX_EAGAIN;
    return stream_put(op, self, ref, peer, capture_credentials(self->passcred, peer, identity), vectors, count, size,
                      rights, right_count, identity->sender.uid, limit);
}

// What a data path returns when the call is not one it takes: the area's lock decides it.
#define UNIX_SLOW INT64_MIN

// The data path of a send of bytes alone on a connected stream (the top of transport.h): what the
// sender checks under its own lock, then the bytes into its peer's queue under the peer's, as
// Linux's unix_stream_sendmsg. Anything else (an error to report, files, a gone peer) is
// UNIX_SLOW, for the area's lock to decide as it always has.
static int64_t stream_send_one(KernelUnix *view, uint32_t ref, const KernelUnixIovec *vectors, size_t count,
                               size_t total, const KernelUnixSendIdentity *identity) {
    Op op;
    KernelUnixEndpoint *self = kernel_transport_begin_one(&op, view, ref);
    if (!self || self->type != KERNEL_UNIX_STREAM || self->state != UNIX_CONNECTED ||
        (self->shutdown & KERNEL_UNIX_SHUT_WR) || !total) {
        end(&op);
        return UNIX_SLOW;
    }
    size_t size = stream_room(self, total);
    int passcred = self->passcred;
    KernelUnixEndpoint *peer = size ? kernel_transport_switch(&op, self->peer) : NULL;
    int64_t result = !size ? -LINUX_EAGAIN : UNIX_SLOW;
    if (peer && peer->state != UNIX_CLOSED && peer->peer == ref && !(peer->shutdown & KERNEL_UNIX_SHUT_RD))
        result = stream_put(&op, self, ref, peer, capture_credentials(passcred, peer, identity), vectors, count, size,
                            NULL, 0, 0, 0);
    end(&op);
    return result;
}

// A datagram's or seqpacket's send: all of it, or nothing.
static int64_t datagram_send(Op *op, KernelUnixEndpoint *self, const KernelUnixName *to,
                             const KernelUnixIovec *vectors, size_t count, size_t total, const KernelUnixRight *rights,
                             unsigned right_count, const KernelUnixSendIdentity *identity, unsigned limit,
                             uint32_t *wait) {
    KernelUnixEndpoint *other = NULL;
    if (self->type == KERNEL_UNIX_SEQPACKET) to = NULL;
    if (total > self->sndbuf - UNIX_DGRAM_SLACK) return -LINUX_EMSGSIZE;
    int error = datagram_target(op, self, to, &other, wait);
    if (error) return error;
    if (self->sent >= self->sndbuf) return -LINUX_EAGAIN; // *wait is the sender
    if (self->passcred && (error = autobind(op, self))) return error;
    uint32_t index;
    KernelUnixMessage *message = new_message(op, self, capture_credentials(self->passcred, other, identity), &index);
    if (!message) return -LINUX_ENOBUFS;
    error = attach_rights(op, message, rights, right_count, identity->sender.uid, limit);
    Cursor cursor = {0, 0};
    if (!error && append(op, self, message, vectors, count, &cursor, total) < total) error = -LINUX_ENOBUFS;
    if (error) {
        detach_rights(op, message);
        free_message(op, index);
        return error;
    }
    enqueue(op, other, index);
    return (int64_t)total;
}

int64_t kernel_unix_send(KernelUnix *view, uint32_t ref, const KernelUnixName *to, const KernelUnixIovec *vectors,
                         size_t count, size_t total, const KernelUnixRight *rights, unsigned right_count,
                         const KernelUnixSendIdentity *identity, unsigned limit, uint32_t *wait) {
    if (right_count > KERNEL_UNIX_SCM_MAX) return -LINUX_EINVAL;
    if (total > INT32_MAX) total = INT32_MAX;
    *wait = ref;
    if (!right_count && !to) {
        int64_t result = stream_send_one(view, ref, vectors, count, total, identity);
        if (result != UNIX_SLOW) return result;
    }
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    int64_t result = !self                                 ? -LINUX_EBADF
                     : self->type == KERNEL_UNIX_STREAM ? stream_send(&op, self, to, vectors, count, total, rights,
                                                                      right_count, identity, limit)
                                                        : datagram_send(&op, self, to, vectors, count, total, rights,
                                                                        right_count, identity, limit, wait);
    end(&op);
    return result;
}

// ---- Receiving ----------------------------------------------------------------------------------

// Hands the rights of `message` to the caller, as many as `capacity` holds; with `peek` they stay
// in the message too. Those beyond are dropped (consumed) or left (peek).
static void take_rights(Op *op, KernelUnixMessage *message, int peek, KernelUnixRight *rights, unsigned capacity,
                        KernelUnixReceived *out) {
    KernelUnixArea *area = op->area;
    int32_t self = op->view->table->self;
    unsigned given = 0;
    for (uint32_t right = message->rights; right;) {
        KernelUnixRightRecord *record = &area->rights[right - 1];
        uint32_t next = record->next;
        int fits = given < capacity;
        KernelUnixEndpoint *target = record->right.kind == KERNEL_UNIX_RIGHT_ENDPOINT
                                         ? lookup(area, record->right.endpoint) : NULL;
        if (fits && record->right.kind == KERNEL_UNIX_RIGHT_ENDPOINT && (!target || add_hold(op, target, self)))
            fits = 0;
        if (fits && description_right(&record->right) &&
            kernel_object_receipt_take(op->view->objects, record->right.description)) fits = 0;
        if (fits) rights[given++] = record->right;
        else out->flags |= KERNEL_UNIX_MSG_CTRUNC;
        if (!peek) {
            if (fits && record->right.kind == KERNEL_UNIX_RIGHT_ENDPOINT) {
                // The hold just taken replaces the right's count.
                KernelUnixUser *user = user_of(area, record->uid, 0);
                if (user && user->inflight) --user->inflight;
                assert(target); // it fits: add_hold took the hold on it
                --target->inflight;
                --area->endpoint_rights;
                record->next = area->free_right;
                area->free_right = right;
            } else if (fits && (record->right.kind == KERNEL_UNIX_RIGHT_HANDLE ||
                                record->right.kind == KERNEL_UNIX_RIGHT_LOCAL_DESC)) {
                // A broker/local hold: the caller fetches and lets go of it; its description's receipt
                // stands in for the queue's reference.
                KernelUnixUser *user = user_of(area, record->uid, 0);
                if (user && user->inflight) --user->inflight;
                if (description_right(&record->right)) drop_description_right(op, &record->right);
                record->next = area->free_right;
                area->free_right = right;
            } else {
                drop_right(op, right);
            }
        }
        right = next;
    }
    if (!peek) {
        message->rights = 0;
        message->right_count = 0;
    }
    out->right_count = given;
}


static void describe_received(KernelUnixArea *area, const KernelUnixMessage *message, KernelUnixReceived *out) {
    out->has_credentials = message->has_credentials;
    out->credentials = message->has_credentials ? message->credentials : missing_message_credentials;
    // The sender lives while its message is charged to it; its name, set once, is read as
    // enter_name publishes it.
    const KernelUnixEndpoint *sender = lookup(area, message->sender);
    if (sender && __atomic_load_n(&sender->name.kind, __ATOMIC_ACQUIRE) != KERNEL_UNIX_NAME_NONE)
        out->from = sender->name;
}

// Where a stream read is: the caller's vectors filled up to `cursor`, `done` bytes, and the first
// message's description (`first`, the caller's `previous` or `out`).
typedef struct {
    Cursor cursor;
    size_t done;
    const KernelUnixReceived *first;
} StreamRead;

// Reads a stream's queue from its head, as both the data path and the area's lock do. The data
// path stops before a message with files and returns UNIX_SLOW; a read that took no bytes yet
// starts again under the area's lock, and one that did (not a peek: that took nothing, and starts
// again) goes on there from the head, where it stopped.
static int64_t stream_read(Op *op, KernelUnixEndpoint *self, const KernelUnixIovec *vectors, size_t count,
                           size_t total, int peek, KernelUnixRight *rights, unsigned capacity, StreamRead *read,
                           KernelUnixReceived *out) {
    KernelUnixArea *area = op->area;
    uint32_t index = self->head;
    size_t skip = 0;
    out->low_water = self->receive_low_water > 0 ? (uint32_t)self->receive_low_water : 1;
    // The head's ancillary data is observable even if no payload bytes fit.
    do {
        KernelUnixMessage *message = &area->messages[index - 1];
        int had_rights = message->rights != 0;
        if (had_rights && op->data_path) return UNIX_SLOW;
        if (!read->first) {
            describe_received(area, message, out);
            read->first = out;
        } else if (self->passcred &&
                   !same_message_credentials(message, read->first->has_credentials ? &read->first->credentials : NULL)) {
            out->stream_boundary = 1;
            break;
        }
        size_t piece = copy_out(op, message, skip, vectors, count, &read->cursor, total - read->done, !peek);
        read->done += piece;
        if (had_rights) {
            take_rights(op, message, peek, rights, capacity, out);
            out->stream_boundary = 1;
        }
        uint32_t next = message->next;
        if (peek) {
            if (had_rights) break;
            skip = 0;
            index = next;
            continue;
        }
        self->queue_bytes -= (uint32_t)piece;
        if (message->length) break;
        // Read whole: it goes, unless the sender is still filling it (it is the tail).
        unlink_head(op, self);
        index = self->head;
        if (had_rights) break;
    } while (index && read->done < total);
    return (int64_t)read->done;
}

// The data path of a receive on a stream (the top of transport.h): its own lock alone, as Linux's
// unix_stream_read_generic takes its queue's. UNIX_SLOW for what the area's lock decides: another
// type, a listener, files.
static int64_t stream_receive_one(KernelUnix *view, uint32_t ref, const KernelUnixIovec *vectors, size_t count,
                                  size_t total, int peek, StreamRead *read, KernelUnixReceived *out) {
    Op op;
    KernelUnixEndpoint *self = kernel_transport_begin_one(&op, view, ref);
    int64_t result = UNIX_SLOW;
    if (!self || self->type != KERNEL_UNIX_STREAM || self->state == UNIX_CLOSED || self->state == UNIX_LISTENING) {
    } else if (!self->head) {
        if (self->error) {
            result = -self->error;
            self->error = 0;
        } else {
            result = (self->shutdown & KERNEL_UNIX_SHUT_RD) ? 0 : -LINUX_EAGAIN;
        }
    } else {
        result = stream_read(&op, self, vectors, count, total, peek, NULL, 0, read, out);
    }
    end(&op);
    return result;
}

int64_t kernel_unix_receive(KernelUnix *view, uint32_t ref, const KernelUnixIovec *vectors, size_t count,
                            size_t total, unsigned flags, KernelUnixRight *rights, unsigned capacity,
                            const KernelUnixReceived *previous, KernelUnixReceived *out) {
    memset(out, 0, sizeof(*out));
    int peek = (flags & KERNEL_UNIX_MSG_PEEK) != 0;
    if (total > INT32_MAX) total = INT32_MAX;
    StreamRead read = {{0, 0}, 0, previous};
    int64_t fast = stream_receive_one(view, ref, vectors, count, total, peek, &read, out);
    if (fast != UNIX_SLOW) return fast;
    if (peek || !read.done) { // start again
        memset(out, 0, sizeof(*out));
        read = (StreamRead){{0, 0}, 0, previous};
    }
    size_t taken = read.done; // the data path's bytes, which stand whatever the rest finds
    Op op;
    begin(&op, view);
    KernelUnixArea *area = op.area;
    KernelUnixEndpoint *self = live(&op, ref);
    int64_t result = 0;
    if (!self) result = -LINUX_EBADF;
    else if (self->state == UNIX_LISTENING) result = -LINUX_EINVAL;
    else if (self->type == KERNEL_UNIX_SEQPACKET && self->state != UNIX_CONNECTED && !self->head)
        result = self->shutdown ? 0 : -LINUX_ENOTCONN;
    else if (!self->head) {
        if (self->error) {
            result = -self->error;
            self->error = 0;
        } else if (self->shutdown & KERNEL_UNIX_SHUT_RD) result = 0;
        else result = -LINUX_EAGAIN;
    } else if (self->type == KERNEL_UNIX_STREAM) {
        result = stream_read(&op, self, vectors, count, total, peek, rights, capacity, &read, out);
    } else {
        uint32_t index = self->head;
        KernelUnixMessage *message = &area->messages[index - 1];
        Cursor cursor = {0, 0};
        describe_received(area, message, out);
        out->length = message->length;
        size_t done = copy_out(&op, message, 0, vectors, count, &cursor, total, 0);
        if (done < message->length) out->flags |= KERNEL_UNIX_MSG_TRUNC;
        if (message->rights) take_rights(&op, message, peek, rights, capacity, out);
        if (!peek) {
            self->queue_bytes -= message->length;
            unlink_head(&op, self);
        }
        result = (int64_t)done;
    }
    end(&op);
    return taken && result <= 0 ? (int64_t)taken : result;
}

void kernel_unix_right_drop(KernelUnix *view, const KernelUnixRight *right, int hold_taken) {
    if (right->kind == KERNEL_UNIX_RIGHT_ENDPOINT) {
        kernel_unix_drop(view, right->endpoint, view->table->self);
        return;
    }
    if (description_right(right) && kernel_object_receipt_drop(view->objects, right->description) &&
        view->reap_descriptions)
        view->reap_descriptions(view->context, retired_kinds(right));
    if (right->kind == KERNEL_UNIX_RIGHT_HANDLE && !hold_taken && view->release_hold)
        view->release_hold(view->context, right->hold);
    else if (right->kind == KERNEL_UNIX_RIGHT_LOCAL_DESC && !hold_taken)
        guest_file_release((GuestFileDescription *)(uintptr_t)right->hold);
}
