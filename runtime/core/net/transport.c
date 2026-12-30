// The instance's local transport (transport.h; refactor/38-loopback.md): records, their lifetimes,
// the bytes in the queues, and who is woken when they change.

#include "transport.h"
#include "inet_local.h"
#include "../linux_errno.h"
#include "core/fd/fasync.h"
#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/instance/object.h"

#include <assert.h>
#include <string.h>

enum {
    // Linux's defaults: net.core.wmem_default and rmem_default.
    TRANSPORT_BUFFER_DEFAULT = 212992,
    // What a message costs its sender's buffer besides its chunks (an skb's overhead).
    TRANSPORT_MESSAGE_CHARGE = 256,
};

// ---- One operation: the lock, and what it leaves to do once released ----------------------------

void kernel_transport_wake_spill(KernelTransportOp *op, unsigned index, uint8_t ev) {
    memset(op->in, 0, sizeof(op->in));
    memset(op->out, 0, sizeof(op->out));
    for (unsigned i = 0; i < op->fast_wake_count; ++i) {
        unsigned idx = op->fast_wake_idx[i];
        if (op->fast_wake_ev[i] & 1u) op->in[idx / 64] |= (uint64_t)1 << (idx % 64);
        if (op->fast_wake_ev[i] & 2u) op->out[idx / 64] |= (uint64_t)1 << (idx % 64);
    }
    op->bitmap_dirty = 1;
    if (ev & 1u) op->in[index / 64] |= (uint64_t)1 << (index % 64);
    if (ev & 2u) op->out[index / 64] |= (uint64_t)1 << (index % 64);
}

static void start(KernelTransportOp *op, KernelTransport *view) {
    op->view = view;
    op->area = view->area;
    op->fast_wake_count = 0;
    op->bitmap_dirty = 0;
    op->closing_count = 0;
    op->collect = 0;
    op->retired_rights = 0;
    op->signal_count = 0;
    op->pool_freed = 0;
    op->data_path = 0;
    op->one = NULL;
    op->reap = 0;
}

void kernel_transport_begin(KernelTransportOp *op, KernelTransport *view) {
    start(op, view);
    memset(op->held, 0, sizeof(op->held));
    kernel_ptable_lock_word(view->table, &view->area->lock);
}

void kernel_transport_grab(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    assert(!op->data_path);
    unsigned index = kernel_transport_index(op, endpoint);
    uint64_t bit = (uint64_t)1 << (index % 64);
    if (op->held[index / 64] & bit) return;
    kernel_ptable_lock_word(op->view->table, &endpoint->lock);
    op->held[index / 64] |= bit;
}

// The slot `ref` names locked, or NULL with nothing held: what it holds is looked at only then.
static KernelTransportEndpoint *lock_one(KernelTransportOp *op, uint32_t ref) {
    uint32_t index = ref & 0xffff;
    if (!index || index > KERNEL_UNIX_ENDPOINTS) return NULL;
    KernelTransportEndpoint *endpoint = &op->area->endpoints[index - 1];
    kernel_ptable_lock_word(op->view->table, &endpoint->lock);
    if (endpoint->type && endpoint->generation == ref >> 16) return op->one = endpoint;
    kernel_ptable_unlock_word(&endpoint->lock);
    return NULL;
}

KernelTransportEndpoint *kernel_transport_begin_one(KernelTransportOp *op, KernelTransport *view, uint32_t ref) {
    start(op, view);
    op->data_path = 1;
    return lock_one(op, ref);
}

KernelTransportEndpoint *kernel_transport_switch(KernelTransportOp *op, uint32_t ref) {
    if (op->one) kernel_ptable_unlock_word(&op->one->lock);
    op->one = NULL;
    return lock_one(op, ref);
}

// The endpoint locks the operation holds go (the area's, if any, after).
static void let_go_of_endpoints(KernelTransportOp *op) {
    if (op->data_path) {
        if (op->one) kernel_ptable_unlock_word(&op->one->lock);
        op->one = NULL;
        return;
    }
    for (unsigned word = 0; word < KERNEL_UNIX_ENDPOINTS / 64; ++word) {
        for (uint64_t bits = op->held[word]; bits; bits &= bits - 1)
            kernel_ptable_unlock_word(&op->area->endpoints[word * 64 + (unsigned)__builtin_ctzll(bits)].lock);
        op->held[word] = 0;
    }
}

// A data path's end: what only the area's lock may do, a closed sender's last message gone.
static void reap(KernelTransportOp *op) {
    uint32_t ref = op->reap;
    op->reap = 0;
    KernelTransportOp structural;
    kernel_transport_begin(&structural, op->view);
    KernelTransportEndpoint *sender = kernel_transport_lookup(structural.area, ref);
    if (sender && sender->state == KERNEL_TRANSPORT_CLOSED && !__atomic_load_n(&sender->charged, __ATOMIC_SEQ_CST)) {
        kernel_transport_grab(&structural, sender);
        kernel_transport_free_endpoint(&structural, sender);
    }
    kernel_transport_end(&structural);
}

// Releases the lock, then lets go of the broker holds that were dropped and wakes whoever waits
// for what changed.
void kernel_transport_end(KernelTransportOp *op) {
    KernelTransportArea *area = op->area;
    int releasing = 0;
    if (op->data_path) {
        // The data path closes nothing and drops no file in flight.
        assert(!op->closing_count && !op->collect && !op->retired_rights);
        let_go_of_endpoints(op);
        if (op->reap) reap(op);
    } else {
        kernel_transport_finish_closing(op);
        if (op->collect) kernel_unix_collect(op);
        // Whether holds were dropped is looked at before the lock is taken again: an op that drops
        // one does so under the lock and then comes here itself, so a list seen empty is one this op
        // need not drain, and the common op takes the instance's lock once.
        releasing = __atomic_load_n(&area->release, __ATOMIC_RELAXED) != 0;
        let_go_of_endpoints(op);
        kernel_ptable_unlock_word(&area->lock);
    }
    while (releasing) {
        int64_t hold = -1;
        uint8_t kind = 0;
        kernel_ptable_lock_word(op->view->table, &area->lock);
        uint32_t index = area->release;
        if (index) {
            KernelUnixRightRecord *record = &area->rights[index - 1];
            area->release = record->next;
            hold = record->right.hold;
            kind = record->right.kind;
            record->next = area->free_right;
            area->free_right = index;
        }
        kernel_ptable_unlock_word(&area->lock);
        if (!index) break;
        if (kind == KERNEL_FILE_RIGHT_LOCAL_DESC) guest_file_release((GuestFileDescription *)(uintptr_t)hold);
        else if (op->view->release_hold) op->view->release_hold(op->view->context, hold);
    }
    if (op->retired_rights && op->view->reap_descriptions)
        op->view->reap_descriptions(op->view->context, op->retired_rights);
    for (unsigned index = 0; index < op->signal_count; ++index) {
        const KernelTransportSignal *signal = &op->signals[index];
        if (signal->urgent) kernel_fasync_urgent_notify(op->view->table, &signal->async, 1);
        else kernel_fasync_notify(op->view->table, &signal->async, 1, signal->code, signal->band);
    }
    if (!op->view->wake) return;
    if (op->pool_freed) kernel_wake_notify(op->view->wake, &area->pool_wake, GUEST_EVENT_OUT);
    uint32_t epoll_events = 0;
    if (!op->bitmap_dirty) {
        for (unsigned i = 0; i < op->fast_wake_count; ++i) {
            unsigned idx = op->fast_wake_idx[i];
            uint32_t events = ((op->fast_wake_ev[i] & 1u) ? GUEST_EVENT_IN : 0) |
                              ((op->fast_wake_ev[i] & 2u) ? GUEST_EVENT_OUT : 0);
            kernel_wake_notify(op->view->wake, &area->endpoints[idx].wake, events);
            if (op->view->epoll_changed) op->view->epoll_changed(op->view->context, idx, events);
            epoll_events |= events;
        }
    } else {
        for (unsigned word = 0; word < KERNEL_UNIX_ENDPOINTS / 64; ++word) {
            uint64_t bits = op->in[word] | op->out[word];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                uint64_t mask = (uint64_t)1 << bit;
                uint32_t events =
                    ((op->in[word] & mask) ? GUEST_EVENT_IN : 0) | ((op->out[word] & mask) ? GUEST_EVENT_OUT : 0);
                kernel_wake_notify(op->view->wake, &area->endpoints[word * 64 + bit].wake, events);
                if (op->view->epoll_changed) op->view->epoll_changed(op->view->context, word * 64 + bit, events);
                epoll_events |= events;
            }
        }
    }
    if (epoll_events && op->view->epoll_wake)
        kernel_wake_notify(op->view->wake, op->view->epoll_wake, epoll_events);
}

// ---- Records ------------------------------------------------------------------------------------

static void spares_release(KernelTransportOp *op, KernelTransportEndpoint *endpoint);

// Whether two fasync settings are the same, member by member: GuestFileAsync has padding before
// owner_identity, which a copy need not keep, so its bytes may differ where its members do not.
static int same_async(const GuestFileAsync *a, const GuestFileAsync *b) {
    return a->owner_type == b->owner_type && a->owner == b->owner && a->signal == b->signal && a->fd == b->fd &&
           a->async == b->async && a->owner_uid == b->owner_uid && a->owner_euid == b->owner_euid &&
           a->owner_identity == b->owner_identity;
}

void kernel_transport_signal(KernelTransportOp *op, const KernelTransportEndpoint *endpoint, int32_t code, int urgent) {
    if (!endpoint->async.owner) return;
    if (!urgent && !endpoint->async.async) return;
    // One signal of a kind for an endpoint in one operation.
    for (unsigned index = 0; index < op->signal_count; ++index) {
        const KernelTransportSignal *signal = &op->signals[index];
        if (signal->urgent == urgent && signal->code == code && same_async(&signal->async, &endpoint->async))
            return;
    }
    if (op->signal_count == KERNEL_TRANSPORT_SIGNALS) return;
    // si_band as Linux's band_table has it for each si_code.
    uint32_t band = code == KERNEL_POLL_IN    ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM | 0x400
                    : code == KERNEL_POLL_OUT ? GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_WRBAND
                    : code == KERNEL_POLL_ERR ? GUEST_EVENT_ERR
                    : code == KERNEL_POLL_HUP ? GUEST_EVENT_HUP | GUEST_EVENT_ERR
                                             : 0;
    op->signals[op->signal_count++] = (KernelTransportSignal){.async = endpoint->async, .code = code,
                                                              .band = band, .urgent = urgent};
}

void kernel_transport_set_async(KernelTransport *view, uint32_t ref, const GuestFileAsync *async) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *self = kernel_transport_open(&op, ref);
    if (self) self->async = *async;
    kernel_transport_end(&op);
}

void kernel_transport_async_state(KernelTransport *view, uint32_t ref, GuestFileAsync *state, unsigned fields) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *self = kernel_transport_open(&op, ref);
    if (self) {
        kernel_fasync_update(&self->async, state, fields);
        *state = self->async;
    } else {
        *state = (GuestFileAsync){0};
    }
    kernel_transport_end(&op);
}

KernelTransportEndpoint *kernel_transport_lookup(KernelTransportArea *area, uint32_t ref) {
    uint32_t index = ref & 0xffff;
    // A data path looks up a message's sender with no area lock, while a structural op may be
    // taking a fresh slot: the count is read and grown atomically (kernel_transport_take). The
    // sender's own slot cannot change meanwhile, as it lives while its message is charged to it.
    if (!index || index > KERNEL_UNIX_ENDPOINTS || index > __atomic_load_n(&area->endpoints_used, __ATOMIC_RELAXED))
        return NULL;
    KernelTransportEndpoint *endpoint = &area->endpoints[index - 1];
    return endpoint->type && endpoint->generation == ref >> 16 ? endpoint : NULL;
}

uint32_t kernel_transport_take(uint32_t *free_list, uint32_t *used, uint32_t capacity,
                               uint32_t *(*next)(KernelTransportArea *, uint32_t), KernelTransportArea *area) {
    uint32_t index = *free_list;
    if (index) {
        *free_list = *next(area, index);
        return index;
    }
    uint32_t count = *used; // the area's lock: no other writer
    if (count >= capacity) return 0;
    __atomic_store_n(used, count + 1, __ATOMIC_RELAXED); // kernel_transport_lookup reads it without
    return count + 1;
}

static uint32_t *message_next(KernelTransportArea *area, uint32_t index) { return &area->messages[index - 1].next; }
static uint32_t *hold_next(KernelTransportArea *area, uint32_t index) { return &area->hold_records[index - 1].next; }
static uint32_t *endpoint_next(KernelTransportArea *area, uint32_t index) { return &area->endpoints[index - 1].next_free; }

KernelTransportEndpoint *kernel_transport_new_endpoint(KernelTransportOp *op, unsigned type) {
    KernelTransportArea *area = op->area;
    uint32_t index = kernel_transport_take(&area->free_endpoint, &area->endpoints_used, KERNEL_UNIX_ENDPOINTS,
                                           endpoint_next, area);
    if (!index) return NULL;
    KernelTransportEndpoint *endpoint = &area->endpoints[index - 1];
    kernel_transport_grab(op, endpoint); // a data path may still look at the slot it named
    uint16_t generation = (uint16_t)(endpoint->generation + 1);
    if (!generation) generation = 1;
    uint32_t in = atomic_load(&endpoint->wake.in), out = atomic_load(&endpoint->wake.out);
    uint32_t lock = atomic_load(&endpoint->lock);
    memset(endpoint, 0, sizeof(*endpoint));
    atomic_store(&endpoint->lock, lock);
    atomic_store(&endpoint->wake.in, in + 1); // a stale watch of the slot sees a change
    atomic_store(&endpoint->wake.out, out + 1);
    endpoint->generation = generation;
    endpoint->type = (uint8_t)type;
    endpoint->state = KERNEL_TRANSPORT_UNCONNECTED;
    endpoint->sndbuf = TRANSPORT_BUFFER_DEFAULT;
    endpoint->rcvbuf = TRANSPORT_BUFFER_DEFAULT;
    return endpoint;
}

void kernel_transport_free_endpoint(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    // An endpoint charged for its own queue (a UDP one's, or AF_UNIX's that sent to itself) is
    // freed as its queue empties, before its release would.
    if (!endpoint->type) return;
    assert(!op->data_path);
    kernel_transport_grab(op, endpoint);
    spares_release(op, endpoint);
    endpoint->type = 0;
    endpoint->state = KERNEL_TRANSPORT_CLOSED;
    endpoint->next_free = op->area->free_endpoint;
    op->area->free_endpoint = kernel_transport_index(op, endpoint) + 1;
}

// ---- Holds --------------------------------------------------------------------------------------

KernelTransportHold *kernel_transport_find_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid,
                                                uint32_t **link_out) {
    uint32_t *link = &endpoint->holds;
    while (*link) {
        KernelTransportHold *hold = &op->area->hold_records[*link - 1];
        if (hold->pid == pid) {
            if (link_out) *link_out = link;
            return hold;
        }
        link = &hold->next;
    }
    return NULL;
}

int kernel_transport_add_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid) {
    KernelTransportHold *hold = kernel_transport_find_hold(op, endpoint, pid, NULL);
    if (!hold) {
        KernelTransportArea *area = op->area;
        uint32_t index = kernel_transport_take(&area->free_hold, &area->holds_used, KERNEL_UNIX_HOLDS, hold_next, area);
        if (!index) return -LINUX_ENFILE;
        hold = &area->hold_records[index - 1];
        *hold = (KernelTransportHold){.next = endpoint->holds, .endpoint = kernel_transport_index(op, endpoint) + 1,
                                      .pid = pid};
        endpoint->holds = index;
    }
    ++hold->count;
    ++endpoint->holders;
    return 0;
}

// Whether nothing refers to it any more: no open file, no file in flight, no listener's queue.
static int unreferenced(const KernelTransportEndpoint *endpoint) {
    return endpoint->state != KERNEL_TRANSPORT_CLOSED && !endpoint->holders && !endpoint->inflight && !endpoint->queued;
}

void kernel_transport_release_later(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    if (unreferenced(endpoint) && op->closing_count < KERNEL_UNIX_ENDPOINTS)
        op->closing[op->closing_count++] = (uint16_t)kernel_transport_index(op, endpoint);
}

void kernel_transport_drop_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid, uint32_t count) {
    uint32_t *link;
    KernelTransportHold *hold = kernel_transport_find_hold(op, endpoint, pid, &link);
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
    kernel_transport_release_later(op, endpoint);
}

// ---- Messages -----------------------------------------------------------------------------------

static void charge(KernelTransportEndpoint *sender, uint32_t bytes) {
    __atomic_fetch_add(&sender->sent, bytes, __ATOMIC_RELAXED);
}

// A message charged to `sender` frees `bytes` of its charge, and (`message`) goes. The sender lives
// while it is charged, so it is looked at without its lock. Whoever sees it closed and charged
// nothing frees it: its release (which closes it, then looks at `charged`) or the receiver
// (which uncharges, then looks at its state), both with sequentially consistent atomics so that
// one of them does; the data path leaves that to its end (op->reap).
static void uncharge(KernelTransportOp *op, uint32_t sender_ref, uint32_t bytes, int message) {
    KernelTransportEndpoint *sender = kernel_transport_lookup(op->area, sender_ref);
    if (!sender) return;
    uint32_t sent = __atomic_load_n(&sender->sent, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&sender->sent, &sent, sent > bytes ? sent - bytes : 0, 1, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
    // A TCP sender's room is its peer's window, which inet_local.c wakes it for (sk_write_space
    // only for a sender that found none): no edge for every read.
    if (sender->domain == KERNEL_TRANSPORT_UNIX) kernel_transport_wake_out(op, sender);
    if (!message) return;
    uint32_t charged = __atomic_load_n(&sender->charged, __ATOMIC_SEQ_CST);
    while (charged && !__atomic_compare_exchange_n(&sender->charged, &charged, charged - 1, 1, __ATOMIC_SEQ_CST,
                                                   __ATOMIC_SEQ_CST)) {
    }
    if (charged != 1 || __atomic_load_n(&sender->state, __ATOMIC_SEQ_CST) != KERNEL_TRANSPORT_CLOSED) return;
    if (!op->data_path) {
        kernel_transport_free_endpoint(op, sender);
        return;
    }
    // A data path frees messages of one stream, whose sender is its peer.
    assert(!op->reap || op->reap == sender_ref);
    op->reap = sender_ref;
}

// The pools' chunks: the AF_UNIX one's first, then the INET one's.
static const uint32_t pool_base[KERNEL_TRANSPORT_POOLS] = {0, KERNEL_UNIX_CHUNKS};
static const uint32_t pool_size[KERNEL_TRANSPORT_POOLS] = {KERNEL_UNIX_CHUNKS, KERNEL_INET_CHUNKS};

static unsigned pool_of_chunk(uint32_t chunk) { return chunk > KERNEL_UNIX_CHUNKS; }

static void pool_lock(KernelTransportOp *op) { kernel_ptable_lock_word(op->view->table, &op->area->pool_lock); }
static void pool_unlock(KernelTransportOp *op) { kernel_ptable_unlock_word(&op->area->pool_lock); }

enum { SPARES = 4 }; // records an endpoint keeps of each kind

// The pools ran dry: they take back the spares of every endpoint whose lock is free now (a try, so
// that a data path, which holds one endpoint's lock, waits for no other). Whether any came back.
static int reclaim_spares(KernelTransportOp *op) {
    KernelTransportArea *area = op->area;
    int any = 0;
    for (uint32_t index = 0; index < area->endpoints_used; ++index) {
        KernelTransportEndpoint *endpoint = &area->endpoints[index];
        if (!endpoint->spare_message_count && !endpoint->spare_chunk_count) continue;
        int mine = endpoint == op->one || (!op->data_path && (op->held[index / 64] >> (index % 64) & 1));
        if (!mine && !kernel_ptable_try_lock_word(op->view->table, &endpoint->lock)) continue;
        any |= endpoint->spare_message_count || endpoint->spare_chunk_count;
        spares_release(op, endpoint);
        if (!mine) kernel_ptable_unlock_word(&endpoint->lock);
    }
    return any;
}

// The data path's spares: those of the endpoint it holds (the top of transport.h).
static KernelTransportEndpoint *spares_of(KernelTransportOp *op) { return op->data_path ? op->one : NULL; }

static uint32_t spare_take(uint32_t *list, uint8_t *count, uint32_t *(*next)(KernelTransportArea *, uint32_t),
                           KernelTransportArea *area) {
    uint32_t index = *list;
    if (!index) return 0;
    *list = *next(area, index);
    --*count;
    return index;
}

static int spare_put(uint32_t *list, uint8_t *count, uint32_t index, uint32_t *(*next)(KernelTransportArea *, uint32_t),
                     KernelTransportArea *area) {
    if (*count >= SPARES) return 0;
    *next(area, index) = *list;
    *list = index;
    ++*count;
    return 1;
}

static uint32_t *chunk_link(KernelTransportArea *area, uint32_t chunk) { return &area->chunk_next[chunk - 1]; }

static uint32_t take_chunk(KernelTransportOp *op, unsigned pool) {
    KernelTransportArea *area = op->area;
    KernelTransportEndpoint *spares = spares_of(op);
    uint32_t spare = spares && pool == KERNEL_TRANSPORT_UNIX
                         ? spare_take(&spares->spare_chunks, &spares->spare_chunk_count, chunk_link, area) : 0;
    if (spare) return spare;
    for (int tries = 0;; ++tries) {
        pool_lock(op);
        uint32_t chunk = area->free_chunk[pool];
        if (chunk) area->free_chunk[pool] = area->chunk_next[chunk - 1];
        else if (area->chunks_used[pool] < pool_size[pool]) chunk = pool_base[pool] + ++area->chunks_used[pool];
        pool_unlock(op);
        if (chunk || tries || pool != KERNEL_TRANSPORT_UNIX || !reclaim_spares(op)) return chunk;
    }
}

static void free_chunk(KernelTransportOp *op, uint32_t chunk) {
    unsigned pool = pool_of_chunk(chunk);
    KernelTransportEndpoint *spares = spares_of(op);
    if (spares && pool == KERNEL_TRANSPORT_UNIX &&
        spare_put(&spares->spare_chunks, &spares->spare_chunk_count, chunk, chunk_link, op->area))
        return;
    pool_lock(op);
    op->area->chunk_next[chunk - 1] = op->area->free_chunk[pool];
    op->area->free_chunk[pool] = chunk;
    if (pool == KERNEL_TRANSPORT_INET && op->area->pool_waiting) {
        op->area->pool_waiting = 0;
        op->pool_freed = 1;
    }
    pool_unlock(op);
}

KernelTransportMessage *kernel_transport_new_message(KernelTransportOp *op, KernelTransportEndpoint *sender,
                                                     uint32_t *index_out) {
    KernelTransportArea *area = op->area;
    KernelTransportEndpoint *spares = spares_of(op);
    uint32_t index = spares ? spare_take(&spares->spare_messages, &spares->spare_message_count, message_next, area) : 0;
    for (int tries = 0; !index; ++tries) {
        pool_lock(op);
        index = kernel_transport_take(&area->free_message, &area->messages_used, KERNEL_UNIX_MESSAGES, message_next,
                                      area);
        pool_unlock(op);
        if (!index && (tries || !reclaim_spares(op))) return NULL;
    }
    KernelTransportMessage *message = &area->messages[index - 1];
    *message = (KernelTransportMessage){.sender = kernel_transport_ref(op, sender), .charge = TRANSPORT_MESSAGE_CHARGE};
    charge(sender, TRANSPORT_MESSAGE_CHARGE);
    __atomic_fetch_add(&sender->charged, 1, __ATOMIC_SEQ_CST);
    *index_out = index;
    return message;
}

void kernel_transport_free_message(KernelTransportOp *op, uint32_t index) {
    KernelTransportArea *area = op->area;
    KernelTransportMessage *message = &area->messages[index - 1];
    if (message->rights) {
        assert(!op->data_path); // the data path frees no message with files
        kernel_unix_message_freed(op, message);
    }
    for (uint32_t chunk = message->first; chunk;) {
        uint32_t next = area->chunk_next[chunk - 1];
        free_chunk(op, chunk);
        chunk = next;
    }
    uncharge(op, message->sender, message->charge, 1);
    KernelTransportEndpoint *spares = spares_of(op);
    if (spares && spare_put(&spares->spare_messages, &spares->spare_message_count, index, message_next, area)) return;
    pool_lock(op);
    message->next = area->free_message;
    area->free_message = index;
    pool_unlock(op);
}

// An endpoint's spares go back to the pools (it is freed).
static void spares_release(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    KernelTransportArea *area = op->area;
    pool_lock(op);
    for (uint32_t chunk; (chunk = spare_take(&endpoint->spare_chunks, &endpoint->spare_chunk_count, chunk_link, area));) {
        area->chunk_next[chunk - 1] = area->free_chunk[KERNEL_TRANSPORT_UNIX];
        area->free_chunk[KERNEL_TRANSPORT_UNIX] = chunk;
    }
    for (uint32_t index;
         (index = spare_take(&endpoint->spare_messages, &endpoint->spare_message_count, message_next, area));) {
        area->messages[index - 1].next = area->free_message;
        area->free_message = index;
    }
    pool_unlock(op);
}

void kernel_transport_enqueue(KernelTransportOp *op, KernelTransportEndpoint *receiver, uint32_t index) {
    KernelTransportMessage *message = &op->area->messages[index - 1];
    message->next = 0;
    if (receiver->tail) op->area->messages[receiver->tail - 1].next = index;
    else receiver->head = index;
    receiver->tail = index;
    ++receiver->queue_count;
    receiver->queue_bytes += message->length;
    kernel_transport_wake_in(op, receiver);
    // AF_UNIX's sk_data_ready: POLL_IN to the receiver's owner. TCP's comes with its window
    // (inet_local.c), not with each message.
    if (receiver->domain == KERNEL_TRANSPORT_UNIX) kernel_transport_signal(op, receiver, KERNEL_POLL_IN, 0);
}

void kernel_transport_unlink_head(KernelTransportOp *op, KernelTransportEndpoint *self) {
    uint32_t index = self->head;
    KernelTransportMessage *message = &op->area->messages[index - 1];
    self->head = message->next;
    if (!self->head) self->tail = 0;
    --self->queue_count;
    // Room for AF_UNIX senders that wait on a full receiver; TCP's wait on their own endpoint.
    if (self->domain == KERNEL_TRANSPORT_UNIX) kernel_transport_wake_out(op, self);
    kernel_transport_free_message(op, index);
}

void kernel_transport_drop_queue(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    kernel_transport_grab(op, endpoint);
    uint32_t index = endpoint->head;
    endpoint->head = endpoint->tail = 0;
    endpoint->queue_bytes = endpoint->queue_count = 0;
    while (index) {
        uint32_t next = op->area->messages[index - 1].next;
        kernel_transport_free_message(op, index);
        index = next;
    }
}

size_t kernel_transport_append(KernelTransportOp *op, KernelTransportEndpoint *sender, KernelTransportMessage *message,
                               const KernelTransportIovec *vectors, size_t count, KernelTransportCursor *cursor,
                               size_t size) {
    KernelTransportArea *area = op->area;
    size_t done = 0;
    while (done < size) {
        size_t used = message->length ? (message->offset + message->length - 1) % KERNEL_UNIX_CHUNK + 1 : 0;
        if (!message->last || used == KERNEL_UNIX_CHUNK || (!message->length && message->offset)) {
            uint32_t chunk = take_chunk(op, sender->domain == KERNEL_TRANSPORT_INET);
            if (!chunk) break;
            area->chunk_next[chunk - 1] = 0;
            if (message->last) area->chunk_next[message->last - 1] = chunk;
            else message->first = chunk;
            if (!message->length) message->offset = 0;
            message->last = chunk;
            message->charge += KERNEL_UNIX_CHUNK;
            charge(sender, KERNEL_UNIX_CHUNK);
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

size_t kernel_transport_copy_out(KernelTransportOp *op, KernelTransportMessage *message, size_t skip,
                                 const KernelTransportIovec *vectors, size_t count, KernelTransportCursor *cursor,
                                 size_t size, int consume) {
    KernelTransportArea *area = op->area;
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

// ---- Releasing ----------------------------------------------------------------------------------

// The last reference to `endpoint` went: its front end's close (Linux's unix_release_sock, or
// tcp_close), then what every endpoint does.
static void release(KernelTransportOp *op, KernelTransportEndpoint *endpoint) {
    KernelTransportArea *area = op->area;
    kernel_transport_grab(op, endpoint);
    if (endpoint->domain == KERNEL_TRANSPORT_INET) {
        kernel_inet_local_released(op, endpoint);
    } else {
        int embryo = endpoint->state == KERNEL_TRANSPORT_EMBRYO;
        if (endpoint->state == KERNEL_TRANSPORT_LISTENING) {
            // Its embryos go with it; each one's client hears of it (ECONNRESET).
            for (uint32_t index = endpoint->accept_head; index;) {
                KernelTransportEndpoint *child = &area->endpoints[index - 1];
                index = child->next_embryo;
                child->queued = 0;
                child->next_embryo = 0;
                kernel_transport_release_later(op, child);
            }
            endpoint->accept_head = endpoint->accept_tail = endpoint->accept_count = 0;
        }
        KernelTransportEndpoint *peer = kernel_transport_open(op, endpoint->peer);
        if (peer) {
            if (endpoint->type != KERNEL_UNIX_DGRAM && peer->peer == kernel_transport_ref(op, endpoint)) {
                peer->shutdown = KERNEL_UNIX_SHUT_BOTH;
                if (endpoint->head || embryo) peer->error = LINUX_ECONNRESET;
                kernel_transport_signal(op, peer, KERNEL_POLL_HUP, 0); // unix_release_sock's
            }
            kernel_transport_wake_in(op, peer);
            kernel_transport_wake_out(op, peer);
        }
        kernel_unix_endpoint_released(op, endpoint);
    }
    endpoint->peer = 0;
    __atomic_store_n(&endpoint->state, KERNEL_TRANSPORT_CLOSED, __ATOMIC_SEQ_CST); // uncharge's other side
    kernel_transport_drop_queue(op, endpoint);
    kernel_transport_wake_in(op, endpoint);
    kernel_transport_wake_out(op, endpoint);
    if (!__atomic_load_n(&endpoint->charged, __ATOMIC_SEQ_CST)) kernel_transport_free_endpoint(op, endpoint);
}

void kernel_transport_finish_closing(KernelTransportOp *op) {
    while (op->closing_count) {
        KernelTransportEndpoint *endpoint = &op->area->endpoints[op->closing[--op->closing_count]];
        if (unreferenced(endpoint)) release(op, endpoint);
    }
}

// ---- Setting up and the process's view ----------------------------------------------------------

void kernel_transport_format(KernelTransportArea *area) {
    area->magic = KERNEL_UNIX_AREA_MAGIC;
    area->version = KERNEL_UNIX_AREA_VERSION;
    area->tcp_rmem[0] = 4096;
    area->tcp_rmem[1] = KERNEL_INET_RCVBUF_DEFAULT;
    area->tcp_rmem[2] = 6291456;
    area->tcp_wmem[0] = 4096;
    area->tcp_wmem[1] = KERNEL_INET_SNDBUF_DEFAULT;
    area->tcp_wmem[2] = 4194304;
}

int kernel_transport_check(const KernelTransportArea *area) {
    return area->magic == KERNEL_UNIX_AREA_MAGIC && area->version == KERNEL_UNIX_AREA_VERSION ? 0 : -LINUX_EINVAL;
}

void kernel_transport_attach(KernelTransport *view, KernelTransportArea *area, KernelTransportData *data,
                             KernelProcessTable *table, KernelWake *wake) {
    *view = (KernelTransport){.area = area, .data = data, .table = table, .wake = wake};
    kernel_mutex_init(&view->locals_lock);
}

int kernel_transport_hold(KernelTransport *view, uint32_t ref, int32_t pid) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *endpoint = kernel_transport_open(&op, ref);
    int error = endpoint ? kernel_transport_add_hold(&op, endpoint, pid) : -LINUX_EBADF;
    kernel_transport_end(&op);
    return error;
}

void kernel_transport_drop(KernelTransport *view, uint32_t ref, int32_t pid) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *endpoint = kernel_transport_open(&op, ref);
    if (endpoint) kernel_transport_drop_hold(&op, endpoint, pid, 1);
    kernel_transport_end(&op);
}

int kernel_transport_held(KernelTransport *view, uint32_t ref, int32_t pid) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *endpoint = kernel_transport_open(&op, ref);
    int held = endpoint && kernel_transport_find_hold(&op, endpoint, pid, NULL);
    kernel_transport_end(&op);
    return held;
}

KernelWakePoint *kernel_transport_point(KernelTransport *view, uint32_t ref) {
    if (ref == KERNEL_TRANSPORT_POOL_REF) return &view->area->pool_wake;
    KernelTransportEndpoint *endpoint = kernel_transport_lookup(view->area, ref);
    return endpoint ? &endpoint->wake : NULL;
}

int kernel_transport_poll_state(KernelTransport *view, uint32_t ref, uint32_t *ready, uint32_t *read_generation,
                                uint32_t *write_generation) {
    kernel_ptable_lock_word(view->table, &view->area->lock);
    KernelTransportEndpoint *self = kernel_transport_lookup(view->area, ref);
    int present = self && self->state != KERNEL_TRANSPORT_CLOSED;
    uint32_t mask = GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    if (present) {
        // Its queue and error are its lock's (the top of transport.h); a datagram peer's queue the
        // area's.
        kernel_ptable_lock_word(view->table, &self->lock);
        mask = self->domain == KERNEL_TRANSPORT_INET ? kernel_inet_local_ready(view->area, self)
                                                     : kernel_unix_ready(view->area, self);
        if (read_generation) *read_generation = atomic_load(&self->wake.in);
        if (write_generation) *write_generation = atomic_load(&self->wake.out);
        kernel_ptable_unlock_word(&self->lock);
    }
    kernel_ptable_unlock_word(&view->area->lock);
    *ready = mask;
    return present;
}

KernelTimeval kernel_transport_timeout(KernelTransport *view, uint32_t ref, int writing) {
    KernelTimeval value = {0};
    kernel_ptable_lock_word(view->table, &view->area->lock);
    const KernelTransportEndpoint *self = kernel_transport_lookup(view->area, ref);
    if (self) value = writing ? self->send_timeout : self->receive_timeout;
    kernel_ptable_unlock_word(&view->area->lock);
    return value;
}

unsigned kernel_transport_type(KernelTransport *view, uint32_t ref) {
    KernelTransportEndpoint *endpoint = kernel_transport_lookup(view->area, ref);
    return endpoint ? endpoint->type : 0;
}

int kernel_transport_live(KernelTransport *view, KernelObjectId id) {
    if (!view) return 0;
    // Liveness has no side effects. Reaping instance locks can call this with its own lock held.
    kernel_ptable_lock_word(view->table, &view->area->lock);
    uint32_t ref = id.generation << 16 | id.index;
    const KernelTransportEndpoint *endpoint = kernel_transport_lookup(view->area, ref);
    int live = endpoint && endpoint->state != KERNEL_TRANSPORT_CLOSED;
    kernel_ptable_unlock_word(&view->area->lock);
    return live;
}

unsigned kernel_transport_count(KernelTransport *view) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    unsigned count = 0;
    for (uint32_t index = 0; index < op.area->endpoints_used; ++index) count += op.area->endpoints[index].type != 0;
    kernel_transport_end(&op);
    return count;
}

void kernel_transport_process_gone(KernelTransport *view, int32_t pid) {
    if (!view || !view->area || pid <= 0) return;
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    for (uint32_t index = 0; index < op.area->endpoints_used; ++index) {
        KernelTransportEndpoint *endpoint = &op.area->endpoints[index];
        if (endpoint->type && endpoint->state != KERNEL_TRANSPORT_CLOSED) kernel_transport_drop_hold(&op, endpoint, pid, 0);
        if (op.closing_count > KERNEL_UNIX_ENDPOINTS - 4) kernel_transport_finish_closing(&op);
    }
    kernel_transport_end(&op);
}

int kernel_transport_own(KernelTransport *view, uint32_t ref, int32_t pid, KernelObjectId owner) {
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *endpoint = kernel_transport_open(&op, ref);
    int error = endpoint ? kernel_transport_add_hold(&op, endpoint, KERNEL_TRANSPORT_OWNER_PID) : -LINUX_EBADF;
    if (!error) {
        endpoint->owner = owner;
        kernel_transport_drop_hold(&op, endpoint, pid, 1);
    }
    kernel_transport_end(&op);
    return error;
}

void kernel_transport_disown(KernelTransport *view, uint32_t ref) {
    kernel_transport_drop(view, ref, KERNEL_TRANSPORT_OWNER_PID);
}

void kernel_transport_sweep_owners(KernelTransport *view) {
    if (!view || !view->area || !view->objects) return;
    if (!__atomic_load_n(&view->area->endpoints_used, __ATOMIC_ACQUIRE)) return;
    // Liveness is asked with the area's lock let go: the objects' lock is not taken inside it.
    // Snapshot owned endpoints in batches so we do not lock/unlock once per endpoint.
    enum { SWEEP_BATCH = 64 };
    struct {
        uint32_t ref;
        KernelObjectId owner;
    } batch[SWEEP_BATCH];
    for (uint32_t cursor = 0; cursor < KERNEL_UNIX_ENDPOINTS;) {
        uint32_t count = 0;
        kernel_ptable_lock_word(view->table, &view->area->lock);
        uint32_t used = view->area->endpoints_used;
        while (cursor < used && count < SWEEP_BATCH) {
            const KernelTransportEndpoint *endpoint = &view->area->endpoints[cursor];
            if (endpoint->type && endpoint->state != KERNEL_TRANSPORT_CLOSED && endpoint->owner.generation) {
                batch[count].ref = ((uint32_t)endpoint->generation << 16) | (cursor + 1u);
                batch[count].owner = endpoint->owner;
                ++count;
            }
            ++cursor;
        }
        int done = cursor >= used;
        kernel_ptable_unlock_word(&view->area->lock);
        for (uint32_t i = 0; i < count; ++i) {
            if (kernel_object_live(view->objects, batch[i].owner)) continue;
            KernelTransportOp op;
            kernel_transport_begin(&op, view);
            KernelTransportEndpoint *gone = kernel_transport_open(&op, batch[i].ref);
            if (gone && kernel_object_same(gone->owner, batch[i].owner)) {
                gone->owner = (KernelObjectId){0, 0};
                kernel_transport_drop_hold(&op, gone, KERNEL_TRANSPORT_OWNER_PID, 0);
            }
            kernel_transport_end(&op);
        }
        if (done) break;
    }
}
