// AF_UNIX endpoints in the instance's shared memory (unix.h; refactor/14-unix-sockets.md).

#include "unix.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/instance/object.h"
#include "../guest.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <string.h>

typedef enum {
    UNIX_UNCONNECTED = 0,
    UNIX_LISTENING,
    UNIX_CONNECTED,
    UNIX_EMBRYO,  // on a listener's accept queue
    UNIX_CLOSED,  // released: kept only while messages it sent are queued (KernelUnixEndpoint.charged)
} UnixState;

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

// ---- One operation: the lock, and what it leaves to do once released ----------------------------

typedef struct {
    KernelUnix *view;
    KernelUnixArea *area;
    uint64_t in[KERNEL_UNIX_ENDPOINTS / 64], out[KERNEL_UNIX_ENDPOINTS / 64];
    uint16_t closing[KERNEL_UNIX_ENDPOINTS]; // endpoints whose last reference went
    unsigned closing_count;
    int collect; // an endpoint closed while endpoints are in flight
    unsigned retired_rights;
} Op;

static void begin(Op *op, KernelUnix *view) {
    op->view = view;
    op->area = view->area;
    memset(op->in, 0, sizeof(op->in));
    memset(op->out, 0, sizeof(op->out));
    op->closing_count = 0;
    op->collect = 0;
    op->retired_rights = 0;
    kernel_ptable_lock_word(view->table, &view->area->lock);
}

static void finish_closing(Op *op);
static void collect(Op *op);

// Releases the lock, then lets go of the broker holds that were dropped and wakes whoever waits
// for what changed.
static void end(Op *op) {
    finish_closing(op);
    if (op->collect) collect(op);
    KernelUnixArea *area = op->area;
    // Whether holds were dropped is looked at before the lock is taken again: an op that drops one
    // does so under the lock and then comes here itself, so a list seen empty is one this op need
    // not drain, and the common op takes the instance's lock once.
    int releasing = __atomic_load_n(&area->release, __ATOMIC_RELAXED) != 0;
    kernel_ptable_unlock_word(&area->lock);
    while (releasing) {
        int64_t hold = -1;
        kernel_ptable_lock_word(op->view->table, &area->lock);
        uint32_t index = area->release;
        if (index) {
            KernelUnixRightRecord *record = &area->rights[index - 1];
            area->release = record->next;
            hold = record->right.hold;
            record->next = area->free_right;
            area->free_right = index;
        }
        kernel_ptable_unlock_word(&area->lock);
        if (!index) break;
        if (op->view->release_hold) op->view->release_hold(op->view->context, hold);
    }
    if (op->retired_rights && op->view->reap_descriptions)
        op->view->reap_descriptions(op->view->context, op->retired_rights);
    if (!op->view->wake) return;
    uint32_t epoll_events = 0;
    for (unsigned word = 0; word < KERNEL_UNIX_ENDPOINTS / 64; ++word) {
        uint64_t bits = op->in[word] | op->out[word];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            uint64_t mask = (uint64_t)1 << bit;
            uint32_t events = ((op->in[word] & mask) ? GUEST_EVENT_IN : 0) | ((op->out[word] & mask) ? GUEST_EVENT_OUT : 0);
            kernel_wake_notify(op->view->wake, &area->endpoints[word * 64 + bit].wake, events);
            if (op->view->epoll_changed) op->view->epoll_changed(op->view->context, word * 64 + bit, events);
            epoll_events |= events;
        }
    }
    if (epoll_events && op->view->epoll_wake)
        kernel_wake_notify(op->view->wake, op->view->epoll_wake, epoll_events);
}

static unsigned index_of(const Op *op, const KernelUnixEndpoint *endpoint) {
    return (unsigned)(endpoint - op->area->endpoints);
}

static void wake_in(Op *op, const KernelUnixEndpoint *endpoint) {
    unsigned index = index_of(op, endpoint);
    op->in[index / 64] |= (uint64_t)1 << (index % 64);
}

static void wake_out(Op *op, const KernelUnixEndpoint *endpoint) {
    unsigned index = index_of(op, endpoint);
    op->out[index / 64] |= (uint64_t)1 << (index % 64);
}

static void wake_both(Op *op, const KernelUnixEndpoint *endpoint) {
    wake_in(op, endpoint);
    wake_out(op, endpoint);
}

// ---- Records ------------------------------------------------------------------------------------

static uint32_t ref_of(const Op *op, const KernelUnixEndpoint *endpoint) {
    return (uint32_t)endpoint->generation << 16 | (index_of(op, endpoint) + 1);
}

static KernelUnixEndpoint *lookup(KernelUnixArea *area, uint32_t ref) {
    uint32_t index = ref & 0xffff;
    if (!index || index > KERNEL_UNIX_ENDPOINTS || index > area->endpoints_used) return NULL;
    KernelUnixEndpoint *endpoint = &area->endpoints[index - 1];
    return endpoint->type && endpoint->generation == ref >> 16 ? endpoint : NULL;
}

// A live endpoint: not released.
static KernelUnixEndpoint *live(Op *op, uint32_t ref) {
    KernelUnixEndpoint *endpoint = lookup(op->area, ref);
    return endpoint && endpoint->state != UNIX_CLOSED ? endpoint : NULL;
}

// Takes a record from its free list, or one never used. 0 when there is none.
static uint32_t take(uint32_t *free_list, uint32_t *used, uint32_t capacity, uint32_t *(*next)(KernelUnixArea *, uint32_t),
                     KernelUnixArea *area) {
    uint32_t index = *free_list;
    if (index) {
        *free_list = *next(area, index);
        return index;
    }
    if (*used >= capacity) return 0;
    return ++*used;
}

static uint32_t *message_next(KernelUnixArea *area, uint32_t index) { return &area->messages[index - 1].next; }
static uint32_t *chunk_next(KernelUnixArea *area, uint32_t index) { return &area->chunk_next[index - 1]; }
static uint32_t *right_next(KernelUnixArea *area, uint32_t index) { return &area->rights[index - 1].next; }
static uint32_t *hold_next(KernelUnixArea *area, uint32_t index) { return &area->hold_records[index - 1].next; }
static uint32_t *endpoint_next(KernelUnixArea *area, uint32_t index) { return &area->endpoints[index - 1].next_free; }

static KernelUnixEndpoint *new_endpoint(Op *op, unsigned type) {
    KernelUnixArea *area = op->area;
    uint32_t index = take(&area->free_endpoint, &area->endpoints_used, KERNEL_UNIX_ENDPOINTS, endpoint_next, area);
    if (!index) return NULL;
    KernelUnixEndpoint *endpoint = &area->endpoints[index - 1];
    uint16_t generation = (uint16_t)(endpoint->generation + 1);
    if (!generation) generation = 1;
    uint32_t in = atomic_load(&endpoint->wake.in), out = atomic_load(&endpoint->wake.out);
    memset(endpoint, 0, sizeof(*endpoint));
    atomic_store(&endpoint->wake.in, in + 1); // a stale watch of the slot sees a change
    atomic_store(&endpoint->wake.out, out + 1);
    endpoint->generation = generation;
    endpoint->type = (uint8_t)type;
    endpoint->state = UNIX_UNCONNECTED;
    endpoint->sndbuf = UNIX_BUFFER_DEFAULT;
    endpoint->rcvbuf = UNIX_BUFFER_DEFAULT;
    return endpoint;
}

static void free_endpoint(Op *op, KernelUnixEndpoint *endpoint) {
    endpoint->type = 0;
    endpoint->state = UNIX_CLOSED;
    endpoint->next_free = op->area->free_endpoint;
    op->area->free_endpoint = index_of(op, endpoint) + 1;
}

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
        uint64_t keys[2] = {name->device, name->inode};
        const unsigned char *bytes = (const unsigned char *)keys;
        for (size_t index = 0; index < sizeof(keys); ++index) hash = (hash ^ bytes[index]) * 16777619u;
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

static void enter_name(Op *op, KernelUnixEndpoint *endpoint, const KernelUnixName *name) {
    endpoint->name = *name;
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

// ---- Holds --------------------------------------------------------------------------------------

static KernelUnixHold *find_hold(Op *op, KernelUnixEndpoint *endpoint, int32_t pid, uint32_t **link_out) {
    uint32_t *link = &endpoint->holds;
    while (*link) {
        KernelUnixHold *hold = &op->area->hold_records[*link - 1];
        if (hold->pid == pid) {
            if (link_out) *link_out = link;
            return hold;
        }
        link = &hold->next;
    }
    return NULL;
}

static int add_hold(Op *op, KernelUnixEndpoint *endpoint, int32_t pid) {
    KernelUnixHold *hold = find_hold(op, endpoint, pid, NULL);
    if (!hold) {
        KernelUnixArea *area = op->area;
        uint32_t index = take(&area->free_hold, &area->holds_used, KERNEL_UNIX_HOLDS, hold_next, area);
        if (!index) return -LINUX_ENFILE;
        hold = &area->hold_records[index - 1];
        *hold = (KernelUnixHold){.next = endpoint->holds, .endpoint = index_of(op, endpoint) + 1, .pid = pid};
        endpoint->holds = index;
    }
    ++hold->count;
    ++endpoint->holders;
    return 0;
}

// Whether nothing refers to it any more: no open file, no file in flight, no listener's queue.
static int unreferenced(const KernelUnixEndpoint *endpoint) {
    return endpoint->state != UNIX_CLOSED && !endpoint->holders && !endpoint->inflight && !endpoint->queued;
}

static void release_later(Op *op, KernelUnixEndpoint *endpoint) {
    if (unreferenced(endpoint) && op->closing_count < KERNEL_UNIX_ENDPOINTS)
        op->closing[op->closing_count++] = (uint16_t)index_of(op, endpoint);
}

// Takes `count` of process `pid`'s holds (all of them when `count` is 0).
static void drop_hold(Op *op, KernelUnixEndpoint *endpoint, int32_t pid, uint32_t count) {
    uint32_t *link;
    KernelUnixHold *hold = find_hold(op, endpoint, pid, &link);
    if (!hold) return;
    if (!count || count > hold->count) count = hold->count;
    hold->count -= count;
    endpoint->holders -= count;
    if (!hold->count) {
        uint32_t index = *link;
        *link = hold->next;
        hold->next = op->area->free_hold;
        op->area->free_hold = index;
    }
    // Only files in flight refer to it now: it may be in a cycle that nothing else reaches.
    if (!endpoint->holders && endpoint->inflight) op->collect = 1;
    release_later(op, endpoint);
}

// ---- Messages -----------------------------------------------------------------------------------

static void uncharge(Op *op, uint32_t sender_ref, uint32_t bytes, int message) {
    KernelUnixEndpoint *sender = lookup(op->area, sender_ref);
    if (!sender) return;
    sender->sent = sender->sent > bytes ? sender->sent - bytes : 0;
    wake_out(op, sender);
    if (!message) return;
    if (sender->charged) --sender->charged;
    if (sender->state == UNIX_CLOSED && !sender->charged) free_endpoint(op, sender);
}

static void free_chunk(Op *op, uint32_t chunk) {
    op->area->chunk_next[chunk - 1] = op->area->free_chunk;
    op->area->free_chunk = chunk;
}

// A right that carries an open file description (KernelUnixRight.description).
static int description_right(const KernelUnixRight *right) {
    return right->kind != KERNEL_UNIX_RIGHT_ENDPOINT && kernel_object_valid(right->description);
}

static void drop_description_right(Op *op, const KernelUnixRight *right) {
    if (kernel_object_inflight_drop(op->view->objects, right->description))
        op->retired_rights |= 1u << right->kind;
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
        if (record->right.kind == KERNEL_UNIX_RIGHT_HANDLE) { // the broker's copy goes once the lock is released (end)
            record->next = area->release;
            area->release = index;
        } else {
            record->next = area->free_right;
            area->free_right = index;
        }
    }
}

// Frees a message that is in no queue any more, with what it still holds.
static void free_message(Op *op, uint32_t index) {
    KernelUnixArea *area = op->area;
    KernelUnixMessage *message = &area->messages[index - 1];
    for (uint32_t right = message->rights; right;) {
        uint32_t next = area->rights[right - 1].next;
        drop_right(op, right);
        right = next;
    }
    for (uint32_t chunk = message->first; chunk;) {
        uint32_t next = area->chunk_next[chunk - 1];
        free_chunk(op, chunk);
        chunk = next;
    }
    uncharge(op, message->sender, message->charge, 1);
    message->next = area->free_message;
    area->free_message = index;
}

static void drop_queue(Op *op, KernelUnixEndpoint *endpoint) {
    uint32_t index = endpoint->head;
    endpoint->head = endpoint->tail = 0;
    endpoint->queue_bytes = endpoint->queue_count = 0;
    while (index) {
        uint32_t next = op->area->messages[index - 1].next;
        free_message(op, index);
        index = next;
    }
}

// Appends the bytes of `vectors` from *cursor (vector, offset) on to `message`, `size` of them.
// Returns how many fit before the chunks ran out.
typedef struct {
    size_t vector, offset;
} Cursor;

static size_t append(Op *op, KernelUnixEndpoint *sender, KernelUnixMessage *message, const KernelUnixIovec *vectors,
                     size_t count, Cursor *cursor, size_t size) {
    KernelUnixArea *area = op->area;
    size_t done = 0;
    while (done < size) {
        size_t used = message->length ? (message->offset + message->length - 1) % KERNEL_UNIX_CHUNK + 1 : 0;
        if (!message->last || used == KERNEL_UNIX_CHUNK || (!message->length && message->offset)) {
            uint32_t chunk = take(&area->free_chunk, &area->chunks_used, KERNEL_UNIX_CHUNKS, chunk_next, area);
            if (!chunk) break;
            area->chunk_next[chunk - 1] = 0;
            if (message->last) area->chunk_next[message->last - 1] = chunk;
            else message->first = chunk;
            if (!message->length) message->offset = 0;
            message->last = chunk;
            message->charge += KERNEL_UNIX_CHUNK;
            sender->sent += KERNEL_UNIX_CHUNK;
            used = 0;
        }
        while (cursor->vector < count && cursor->offset == vectors[cursor->vector].length) {
            ++cursor->vector;
            cursor->offset = 0;
        }
        if (cursor->vector >= count) break;
        size_t piece = KERNEL_UNIX_CHUNK - used;
        size_t left = vectors[cursor->vector].length - cursor->offset;
        if (piece > left) piece = left;
        if (piece > size - done) piece = size - done;
        memcpy(op->view->data->chunks[message->last - 1] + used,
               (const char *)vectors[cursor->vector].base + cursor->offset, piece);
        cursor->offset += piece;
        message->length += (uint32_t)piece;
        done += piece;
    }
    return done;
}

// Copies up to `size` bytes of `message` from byte `skip` of what is unread into `vectors` at
// *cursor. With `consume`, the bytes go, and whole chunks with them.
static size_t copy_out(Op *op, KernelUnixMessage *message, size_t skip, const KernelUnixIovec *vectors, size_t count,
                       Cursor *cursor, size_t size, int consume) {
    KernelUnixArea *area = op->area;
    size_t done = 0;
    uint32_t chunk = message->first;
    size_t position = message->offset + skip; // within the chain from `chunk`
    while (chunk && position >= KERNEL_UNIX_CHUNK) {
        chunk = area->chunk_next[chunk - 1];
        position -= KERNEL_UNIX_CHUNK;
    }
    size_t available = message->length > skip ? message->length - skip : 0;
    if (size > available) size = available;
    while (done < size && chunk) {
        while (cursor->vector < count && cursor->offset == vectors[cursor->vector].length) {
            ++cursor->vector;
            cursor->offset = 0;
        }
        if (cursor->vector >= count) break;
        size_t piece = KERNEL_UNIX_CHUNK - position;
        size_t left = vectors[cursor->vector].length - cursor->offset;
        if (piece > left) piece = left;
        if (piece > size - done) piece = size - done;
        memcpy((char *)vectors[cursor->vector].base + cursor->offset, op->view->data->chunks[chunk - 1] + position, piece);
        cursor->offset += piece;
        position += piece;
        done += piece;
        if (position == KERNEL_UNIX_CHUNK) {
            chunk = area->chunk_next[chunk - 1];
            position = 0;
        }
    }
    if (consume && done) {
        message->offset += (uint32_t)done;
        message->length -= (uint32_t)done;
        // Chunks read whole go, and their charge with them, so a writer waiting for room may go on.
        uint32_t freed = 0;
        while (message->first && (message->offset >= KERNEL_UNIX_CHUNK || !message->length)) {
            uint32_t next = area->chunk_next[message->first - 1];
            if (!message->length && message->offset < KERNEL_UNIX_CHUNK && message->first == message->last) {
                // The last chunk, read up to where the writer is: it stays for the writer's next bytes.
                break;
            }
            free_chunk(op, message->first);
            message->first = next;
            if (!next) message->last = 0;
            message->offset = message->offset >= KERNEL_UNIX_CHUNK ? message->offset - KERNEL_UNIX_CHUNK : 0;
            freed += KERNEL_UNIX_CHUNK;
        }
        if (freed) {
            message->charge -= freed;
            uncharge(op, message->sender, freed, 0);
        }
    }
    return done;
}

static const KernelUnixCredentials missing_message_credentials = {0, 65534, 65534};

static int same_message_credentials(const KernelUnixMessage *message, const KernelUnixCredentials *credentials) {
    if (!credentials) return !message->has_credentials;
    return message->has_credentials && message->credentials.pid == credentials->pid &&
           message->credentials.uid == credentials->uid && message->credentials.gid == credentials->gid;
}

// ---- Releasing ----------------------------------------------------------------------------------

// The last reference to `endpoint` went: what Linux's unix_release_sock does.
static void release(Op *op, KernelUnixEndpoint *endpoint) {
    KernelUnixArea *area = op->area;
    int embryo = endpoint->state == UNIX_EMBRYO;
    if (endpoint->state == UNIX_LISTENING) {
        // Its embryos go with it; each one's client hears of it (ECONNRESET).
        for (uint32_t index = endpoint->accept_head; index;) {
            KernelUnixEndpoint *child = &area->endpoints[index - 1];
            index = child->next_embryo;
            child->queued = 0;
            child->next_embryo = 0;
            release_later(op, child);
        }
        endpoint->accept_head = endpoint->accept_tail = endpoint->accept_count = 0;
    }
    KernelUnixEndpoint *peer = lookup(area, endpoint->peer);
    if (peer && peer->state != UNIX_CLOSED) {
        if (endpoint->type != KERNEL_UNIX_DGRAM && peer->peer == ref_of(op, endpoint)) {
            peer->shutdown = KERNEL_UNIX_SHUT_BOTH;
            if (endpoint->head || embryo) peer->error = LINUX_ECONNRESET;
        }
        wake_both(op, peer);
    }
    endpoint->peer = 0;
    remove_name(op, endpoint);
    endpoint->state = UNIX_CLOSED;
    op->retired_rights |= 1u << KERNEL_UNIX_RIGHT_ENDPOINT;
    drop_queue(op, endpoint);
    wake_both(op, endpoint);
    if (area->endpoint_rights) op->collect = 1;
    if (!endpoint->charged) free_endpoint(op, endpoint);
}

static void finish_closing(Op *op) {
    while (op->closing_count) {
        KernelUnixEndpoint *endpoint = &op->area->endpoints[op->closing[--op->closing_count]];
        if (unreferenced(endpoint)) release(op, endpoint);
    }
}

// ---- Collecting cycles of files in flight (Linux's unix_gc) ------------------------------------

typedef void (*RightVisitor)(Op *op, KernelUnixEndpoint *target, uint16_t *stack, unsigned *depth);

// Every endpoint right in the queues of `endpoint`, its own and its embryos'.
static void each_right(Op *op, KernelUnixEndpoint *endpoint, RightVisitor visit, uint16_t *stack, unsigned *depth) {
    KernelUnixArea *area = op->area;
    for (KernelUnixEndpoint *queue = endpoint; queue;) {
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
static void collect(Op *op) {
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
    finish_closing(op);
}

// ---- Setting up ---------------------------------------------------------------------------------

void kernel_unix_format(KernelUnixArea *area) {
    area->magic = KERNEL_UNIX_AREA_MAGIC;
    area->version = KERNEL_UNIX_AREA_VERSION;
}

int kernel_unix_check(const KernelUnixArea *area) {
    return area->magic == KERNEL_UNIX_AREA_MAGIC && area->version == KERNEL_UNIX_AREA_VERSION ? 0 : -LINUX_EINVAL;
}

void kernel_unix_attach(KernelUnix *view, KernelUnixArea *area, KernelUnixData *data, KernelProcessTable *table,
                        KernelWake *wake) {
    *view = (KernelUnix){.area = area, .data = data, .table = table, .wake = wake};
    kernel_mutex_init(&view->locals_lock);
}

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

int kernel_unix_hold(KernelUnix *view, uint32_t ref, int32_t pid) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = live(&op, ref);
    int error = endpoint ? add_hold(&op, endpoint, pid) : -LINUX_EBADF;
    end(&op);
    return error;
}

void kernel_unix_drop(KernelUnix *view, uint32_t ref, int32_t pid) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = live(&op, ref);
    if (endpoint) drop_hold(&op, endpoint, pid, 1);
    end(&op);
}

int kernel_unix_held(KernelUnix *view, uint32_t ref, int32_t pid) {
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *endpoint = live(&op, ref);
    int held = endpoint && find_hold(&op, endpoint, pid, NULL);
    end(&op);
    return held;
}

KernelWakePoint *kernel_unix_point(KernelUnix *view, uint32_t ref) {
    KernelUnixEndpoint *endpoint = lookup(view->area, ref);
    return endpoint ? &endpoint->wake : NULL;
}

unsigned kernel_unix_type(KernelUnix *view, uint32_t ref) {
    KernelUnixEndpoint *endpoint = lookup(view->area, ref);
    return endpoint ? endpoint->type : 0;
}

int kernel_unix_description_live(KernelUnix *view, KernelObjectId id) {
    if (!view) return 0;
    // Liveness has no side effects. Reaping instance locks can call this with its own lock held.
    kernel_ptable_lock_word(view->table, &view->area->lock);
    uint32_t ref = id.generation << 16 | id.index;
    const KernelUnixEndpoint *endpoint = lookup(view->area, ref);
    int live = endpoint && endpoint->state != UNIX_CLOSED;
    kernel_ptable_unlock_word(&view->area->lock);
    return live;
}

unsigned kernel_unix_count(KernelUnix *view) {
    Op op;
    begin(&op, view);
    unsigned count = 0;
    for (uint32_t index = 0; index < op.area->endpoints_used; ++index) count += op.area->endpoints[index].type != 0;
    end(&op);
    return count;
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
    return endpoint->state != UNIX_LISTENING && (uint64_t)endpoint->sent * 4 <= endpoint->sndbuf;
}

int kernel_unix_poll_state(KernelUnix *view, uint32_t ref, uint32_t *ready,
                           uint32_t *read_generation, uint32_t *write_generation) {
    kernel_ptable_lock_word(view->table, &view->area->lock);
    KernelUnixEndpoint *self = lookup(view->area, ref);
    int present = self && self->state != UNIX_CLOSED;
    uint32_t mask = 0;
    if (!present) mask = GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    else {
        if (self->error) mask |= GUEST_EVENT_ERR;
        if (self->shutdown == KERNEL_UNIX_SHUT_BOTH) mask |= GUEST_EVENT_HUP;
        if (self->shutdown & KERNEL_UNIX_SHUT_RD) mask |= GUEST_EVENT_RDHUP | GUEST_EVENT_IN;
        if (self->head || self->accept_head) mask |= GUEST_EVENT_IN;
        int ready_out = writable(self);
        if (self->type == KERNEL_UNIX_STREAM) {
            if (self->state == UNIX_UNCONNECTED) mask |= GUEST_EVENT_HUP;
        } else {
            if (self->type == KERNEL_UNIX_SEQPACKET && self->state == UNIX_UNCONNECTED) mask |= GUEST_EVENT_HUP;
            KernelUnixEndpoint *peer = ready_out ? lookup(view->area, self->peer) : NULL;
            if (peer && peer->state != UNIX_CLOSED && peer->peer != ref && peer->queue_count > UNIX_DGRAM_QLEN)
                ready_out = 0;
        }
        if (ready_out) mask |= GUEST_EVENT_OUT;
        if (read_generation) *read_generation = atomic_load(&self->wake.in);
        if (write_generation) *write_generation = atomic_load(&self->wake.out);
    }
    kernel_ptable_unlock_word(&view->area->lock);
    *ready = mask;
    return present;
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
        if (value < 0) value = 0;
        if (buffer && value > UNIX_BUFFER_MAX) value = UNIX_BUFFER_MAX; // net.core.wmem_max and rmem_max
        switch (option) {
        case KERNEL_UNIX_OPTION_SNDBUF:
            self->sndbuf = (uint32_t)value * 2 < UNIX_SNDBUF_MIN ? UNIX_SNDBUF_MIN : (uint32_t)value * 2;
            wake_out(&op, self);
            break;
        case KERNEL_UNIX_OPTION_RCVBUF:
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
    KernelUnixArea *area = op->area;
    uint32_t index = take(&area->free_message, &area->messages_used, KERNEL_UNIX_MESSAGES, message_next, area);
    if (!index) return NULL;
    KernelUnixMessage *message = &area->messages[index - 1];
    *message = (KernelUnixMessage){.sender = ref_of(op, sender), .charge = UNIX_MESSAGE_CHARGE};
    if (credentials) {
        message->credentials = *credentials;
        message->has_credentials = 1;
    }
    sender->sent += UNIX_MESSAGE_CHARGE;
    ++sender->charged;
    *index_out = index;
    return message;
}

static void enqueue(Op *op, KernelUnixEndpoint *receiver, uint32_t index) {
    KernelUnixMessage *message = &op->area->messages[index - 1];
    message->next = 0;
    if (receiver->tail) op->area->messages[receiver->tail - 1].next = index;
    else receiver->head = index;
    receiver->tail = index;
    ++receiver->queue_count;
    receiver->queue_bytes += message->length;
    wake_in(op, receiver);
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

static const KernelUnixCredentials *capture_credentials(const KernelUnixEndpoint *sender,
                                                        const KernelUnixEndpoint *receiver,
                                                        const KernelUnixSendIdentity *identity) {
    if (identity->claimed) return identity->claimed;
    // Before accept the peer has a queue but no socket description on which to enable SO_PASSCRED.
    return sender->passcred || receiver->passcred || receiver->state == UNIX_EMBRYO ? &identity->sender : NULL;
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
    if (self->sent >= self->sndbuf) return -LINUX_EAGAIN;
    size_t room = self->sndbuf - self->sent;
    size_t size = total < room ? total : room;
    Cursor cursor = {0, 0};
    const KernelUnixCredentials *credentials = capture_credentials(self, peer, identity);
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
    int error = attach_rights(op, message, rights, right_count, identity->sender.uid, limit);
    size_t done = error ? 0 : append(op, self, message, vectors, count, &cursor, size);
    if (!done) {
        detach_rights(op, message);
        free_message(op, index);
        return error ? error : -LINUX_ENOBUFS;
    }
    enqueue(op, peer, index);
    return (int64_t)done;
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
    KernelUnixMessage *message = new_message(op, self, capture_credentials(self, other, identity), &index);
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
    Op op;
    begin(&op, view);
    KernelUnixEndpoint *self = live(&op, ref);
    *wait = ref;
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
                --target->inflight;
                --area->endpoint_rights;
                record->next = area->free_right;
                area->free_right = right;
            } else if (fits && record->right.kind == KERNEL_UNIX_RIGHT_HANDLE) {
                // A broker hold: the caller fetches and lets go of it; its description's receipt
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

static void unlink_head(Op *op, KernelUnixEndpoint *self) {
    uint32_t index = self->head;
    KernelUnixMessage *message = &op->area->messages[index - 1];
    self->head = message->next;
    if (!self->head) self->tail = 0;
    --self->queue_count;
    wake_out(op, self); // room for senders that wait on a full receiver
    free_message(op, index);
}

static void describe_received(KernelUnixArea *area, const KernelUnixMessage *message, KernelUnixReceived *out) {
    out->has_credentials = message->has_credentials;
    out->credentials = message->has_credentials ? message->credentials : missing_message_credentials;
    const KernelUnixEndpoint *sender = lookup(area, message->sender);
    if (sender) out->from = sender->name;
}

int64_t kernel_unix_receive(KernelUnix *view, uint32_t ref, const KernelUnixIovec *vectors, size_t count,
                            size_t total, unsigned flags, KernelUnixRight *rights, unsigned capacity,
                            const KernelUnixReceived *previous, KernelUnixReceived *out) {
    memset(out, 0, sizeof(*out));
    int peek = (flags & KERNEL_UNIX_MSG_PEEK) != 0;
    if (total > INT32_MAX) total = INT32_MAX;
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
        Cursor cursor = {0, 0};
        size_t done = 0;
        uint32_t index = self->head;
        size_t skip = 0;
        const KernelUnixReceived *first = previous;
        // The head's ancillary data is observable even if no payload bytes fit.
        do {
            KernelUnixMessage *message = &area->messages[index - 1];
            if (!first) {
                describe_received(area, message, out);
                first = out;
            } else if (self->passcred &&
                       !same_message_credentials(message, first->has_credentials ? &first->credentials : NULL)) {
                out->stream_boundary = 1;
                break;
            }
            size_t piece = copy_out(&op, message, skip, vectors, count, &cursor, total - done, !peek);
            done += piece;
            int had_rights = message->rights != 0;
            if (had_rights) {
                take_rights(&op, message, peek, rights, capacity, out);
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
            unlink_head(&op, self);
            index = self->head;
            if (had_rights) break;
        } while (index && done < total);
        result = (int64_t)done;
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
    return result;
}

void kernel_unix_right_drop(KernelUnix *view, const KernelUnixRight *right, int hold_taken) {
    if (right->kind == KERNEL_UNIX_RIGHT_ENDPOINT) {
        kernel_unix_drop(view, right->endpoint, view->table->self);
        return;
    }
    if (description_right(right) && kernel_object_receipt_drop(view->objects, right->description) &&
        view->reap_descriptions)
        view->reap_descriptions(view->context, 1u << right->kind);
    if (right->kind == KERNEL_UNIX_RIGHT_HANDLE && !hold_taken && view->release_hold)
        view->release_hold(view->context, right->hold);
}

// ---- A process gone -----------------------------------------------------------------------------

void kernel_unix_process_gone(KernelUnix *view, int32_t pid) {
    if (!view || !view->area || pid <= 0) return;
    Op op;
    begin(&op, view);
    for (uint32_t index = 0; index < op.area->endpoints_used; ++index) {
        KernelUnixEndpoint *endpoint = &op.area->endpoints[index];
        if (endpoint->type && endpoint->state != UNIX_CLOSED) drop_hold(&op, endpoint, pid, 0);
        if (op.closing_count > KERNEL_UNIX_ENDPOINTS - 4) finish_closing(&op);
    }
    end(&op);
}
