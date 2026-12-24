// The 64-bit Android Binder device ABI. Each open owns one endpoint in an
// instance-local Binder domain. Guest addresses are only used by the worker
// that owns the receiving address space.
#include "binder.h"

#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "core/host_memory.h"
#include "core/host_sync.h"
#include "core/guest.h"
#include "core/instance/instance.h"
#include "core/instance/record_ring.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/file_right.h"
#include "core/net/socket.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define BINDER_IO(dir, type, nr, size) ((uint32_t)(dir) << 30 | (uint32_t)(size) << 16 | (type) << 8 | (nr))
#define BC(nr, size) BINDER_IO((size) != 0, 'c', nr, size)
#define BR(nr, size) BINDER_IO((size) ? 2u : 0u, 'r', nr, size)
#define BINDER_OBJECT_TYPE(a, b) ((uint32_t)(a) << 24 | (b) << 16 | ('*' << 8) | 0x85u)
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
    BR_NOOP = BR(12, 0), BR_SPAWN_LOOPER = BR(13, 0),
    BR_TRANSACTION = BR(2, 64), BR_REPLY = BR(3, 64), BR_DEAD_REPLY = BR(5, 0),
    BR_TRANSACTION_COMPLETE = BR(6, 0), BR_INCREFS = BR(7, 16), BR_ACQUIRE = BR(8, 16),
    BR_RELEASE = BR(9, 16), BR_DECREFS = BR(10, 16),
    BR_DEAD_BINDER = BR(15, 8), BR_CLEAR_DEATH_NOTIFICATION_DONE = BR(16, 8),
    BR_FAILED_REPLY = BR(17, 0),
    BINDER_TYPE_BINDER = BINDER_OBJECT_TYPE('s', 'b'), BINDER_TYPE_WEAK_BINDER = BINDER_OBJECT_TYPE('w', 'b'),
    BINDER_TYPE_HANDLE = BINDER_OBJECT_TYPE('s', 'h'), BINDER_TYPE_WEAK_HANDLE = BINDER_OBJECT_TYPE('w', 'h'),
    BINDER_TYPE_FD = BINDER_OBJECT_TYPE('f', 'd'), BINDER_TYPE_PTR = BINDER_OBJECT_TYPE('p', 't'),
    BINDER_TYPE_FDA = (uint32_t)'f' << 24 | (uint32_t)'d' << 16 | (uint32_t)'a' << 8 | 0x85u,
    BINDER_BUFFER_HAS_PARENT = 1,
    TF_ONE_WAY = 1, TF_ACCEPT_FDS = 0x10, TF_CLEAR_BUF = 0x20, FLAT_ACCEPTS_FDS = 0x100,
    // TX_TAKING: its sender is taking the files it carries, before it is queued. TX_INSTALLING:
    // its receiver is installing them, before it is delivered. TX_RETIRED: ended, its files not
    // let go of yet ("Files in flight", below).
    TX_QUEUED = 1, TX_DELIVERED, TX_REPLIED, TX_TAKING, TX_INSTALLING, TX_RETIRED,
    PROC_MAPPED = 1,
    NODE_HAS_WEAK = 1, NODE_HAS_STRONG = 2, NODE_PENDING_WEAK = 4, NODE_PENDING_STRONG = 8,
    DEATH_ARMED = 1, DEATH_QUEUED, DEATH_DELIVERED, DEATH_CLEAR_QUEUED,
    BINDER_MAP_MAX = 4 * 1024 * 1024,
    BINDER_ARENA_BLOCKS = HOST_BINDER_ARENA_BYTES / HOST_BINDER_ARENA_BLOCK,
};
#undef BINDER_IO
#undef BC
#undef BR
#undef BINDER_OBJECT_TYPE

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

typedef struct {
    uint32_t type, pad;
    uint64_t num_fds, parent, parent_offset;
} BinderFdArray;

_Static_assert(sizeof(BinderWriteRead) == 48, "binder_write_read ABI");
_Static_assert(sizeof(BinderTransaction) == 64, "binder_transaction_data ABI");
_Static_assert(sizeof(BinderObject) == 24, "flat_binder_object ABI");
_Static_assert(sizeof(BinderBuffer) == 40, "binder_buffer_object ABI");
_Static_assert(sizeof(BinderFdArray) == 32, "binder_fd_array_object ABI");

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

static KernelBinderTransaction *pending_reply(KernelBinder *binder, uint32_t proc, int32_t tid);
static int awaiting_reply(KernelBinder *binder, uint32_t proc, int32_t tid);
static unsigned next_transaction(const KernelBinder *binder, unsigned start);
static uint64_t buffer_size(const KernelBinderTransaction *tx);
static uint64_t buffer_offset(KernelBinder *binder, uint32_t proc, uint64_t size, uint64_t length);

static void lock(Instance *instance) {
    kernel_ptable_lock_word(instance->processes, &instance->binder->lock);
}

// Record destinations while publishing work under the Binder lock. A caller
// may queue work for several owners (object notices, completion and reply).
static void wake_proc(KernelBinder *binder, uint32_t proc) {
    if (!proc) return;
    unsigned slot = proc - 1;
    binder->wake_pending[slot / 64] |= UINT64_C(1) << (slot % 64);
}

// Files in flight. The Binder lock is one of the words the instance's broker waits for (as it
// reaps a process: kernel_binder_process_gone), and taking a file from a descriptor, installing
// one and letting go of one all ask the broker (a host file is the broker's hold of its handle).
// So none of it happens under the lock (core/instance/process_table.h, kernel_ptable_may_ask_broker):
// a thread that waited for the broker's answer with the lock held, while the broker waited for
// the lock, would wait for good, and the instance with it. A transaction's files change hands
// under the lock and are worked on outside it, as Linux queues a transaction's descriptors
// (binder_txn_fd_fixup) and installs them in the receiving task, outside the locks of the send:
//   - its sender takes them between two holds of the lock, the transaction TX_TAKING in between:
//     a slot nobody else delivers, which the end of its target only empties (orphan_taking);
//   - its receiver installs them the same way, the transaction TX_INSTALLING: off every list, and
//     still the owner of the files, which the receiver has only a copy of until it is delivered;
//   - a transaction that ends with files (its target gone, its delivery failed) is TX_RETIRED,
//     and whoever lets go of the lock lets go of the files after it.
// A file is let go of at most once: it leaves the shared records, under the lock, before the
// thread that took it out lets go of it. A process killed in between leaves that file held
// until the instance ends (refactor/90-known-defects.md).
static void drain_retired(Instance *instance) {
    KernelBinder *binder = instance->binder;
    for (;;) {
        KernelBinderFd files[KERNEL_BINDER_FDS];
        unsigned count = 0;
        kernel_ptable_lock_word(instance->processes, &binder->lock);
        uint32_t slot = binder->retired;
        if (slot) {
            KernelBinderTransaction *tx = &binder->transactions[slot - 1];
            binder->retired = tx->link.next;
            count = tx->fd_count;
            memcpy(files, tx->fds, count * sizeof(*files));
            tx->fd_count = 0;
            tx->link = (KernelBinderLink){0};
            tx->state = 0;
            binder->transaction_live[(slot - 1) / 64] &= ~(UINT64_C(1) << ((slot - 1) & 63));
        }
        kernel_ptable_unlock_word(&binder->lock);
        if (!slot) return;
        for (unsigned i = 0; i < count; ++i) kernel_file_right_release(instance, &files[i].right);
    }
}

static void unlock(Instance *instance) {
    KernelBinder *binder = instance->binder;
    uint64_t pending[(KERNEL_BINDER_PROCS + 63) / 64];
    memcpy(pending, binder->wake_pending, sizeof(pending));
    memset(binder->wake_pending, 0, sizeof(pending));
    // Looked at under the lock: what this hold retired, and what a process that died before it
    // could drain left.
    int retired = binder->retired != 0;
    kernel_ptable_unlock_word(&binder->lock);
    // Never enter a wait queue with the Binder lock held. Readers register
    // before rechecking under the lock, so coalescing per endpoint is safe.
    for (size_t word = 0; word < sizeof(pending) / sizeof(pending[0]); ++word)
        for (uint64_t bits = pending[word]; bits; bits &= bits - 1) {
            size_t slot = word * 64 + (unsigned)__builtin_ctzll(bits);
            if (kernel_current && kernel_current->record.log)
                record_ipc(kernel_current, REC_BINDER_NOTIFY, slot + 1, 0, 0, 0, 0, 0, 0, 0);
            kernel_wake_notify(instance->wake, &binder->changed[slot], GUEST_EVENT_IN);
        }
    if (retired) drain_retired(instance);
}

// Called with the Binder lock. The shared ring is the trace sink for every
// worker; it does not depend on a worker's stderr or on host filesystem access.
static void trace_event(KernelBinder *binder, uint32_t kind, uint32_t proc, uint32_t peer,
                        uint32_t node, uint32_t code, int result, uint64_t transaction,
                        uint64_t pointer, uint64_t cookie) {
    // Transaction edges are published while both request and reply still exist.
    // A notice sequence is distinct from the node lifetime it refers to.
    if (kernel_current && kernel_current->record.log && kind != KERNEL_BINDER_TRACE_QUEUE &&
        kind != KERNEL_BINDER_TRACE_REPLY && kind != KERNEL_BINDER_TRACE_WAIT &&
        kind != KERNEL_BINDER_TRACE_DELIVER && kind != KERNEL_BINDER_TRACE_NOTICE) {
        _Static_assert(REC_BINDER_FAIL - REC_BINDER_OPEN == KERNEL_BINDER_TRACE_FAIL - 1, "Binder event order");
        uint64_t object = node && node <= KERNEL_BINDER_NODES ? binder->nodes[node - 1].generation : 0;
        record_ipc(kernel_current, REC_BINDER_OPEN + kind - 1, object, transaction, 0,
                   peer && peer <= KERNEL_BINDER_PROCS ? binder->procs[peer - 1].pid : 0, 0, code, result, 0);
    }
    if (!binder->trace_enabled) return;
    uint64_t sequence = ++binder->trace_next;
    if (kind <= KERNEL_BINDER_TRACE_FAIL) ++binder->trace_counts[kind];
    int32_t pid = kernel_current && kernel_current->process ? kernel_current->process->pid : 0;
    int32_t tid = kernel_current ? kernel_current->tid : 0;
    int32_t peer_pid = peer && peer <= KERNEL_BINDER_PROCS ? binder->procs[peer - 1].pid : 0;
    uint32_t domain = proc && proc <= KERNEL_BINDER_PROCS ? binder->procs[proc - 1].domain : 0;
    binder->trace[(sequence - 1) % KERNEL_BINDER_TRACE_EVENTS] = (KernelBinderTraceEvent){
        .sequence = sequence, .time_ns = (uint64_t)kernel_clock_monotonic_ns(),
        .transaction = transaction, .pointer = pointer, .cookie = cookie,
        .pid = pid, .tid = tid, .peer_pid = peer_pid, .result = result,
        .kind = kind, .domain = domain, .proc = proc, .peer = peer, .node = node, .code = code,
    };
}

static const char *trace_kind(uint32_t kind) {
    static const char *const names[] = {
        "unknown", "open", "close", "queue", "deliver", "reply", "free",
        "notice", "ref", "death", "wait", "fail",
    };
    return kind < sizeof(names) / sizeof(names[0]) ? names[kind] : names[0];
}

static const char *trace_command(uint32_t command) {
    switch (command) {
    case BC_INCREFS: return "BC_INCREFS";
    case BC_ACQUIRE: return "BC_ACQUIRE";
    case BC_RELEASE: return "BC_RELEASE";
    case BC_DECREFS: return "BC_DECREFS";
    case BC_INCREFS_DONE: return "BC_INCREFS_DONE";
    case BC_ACQUIRE_DONE: return "BC_ACQUIRE_DONE";
    case BR_TRANSACTION: return "BR_TRANSACTION";
    case BR_REPLY: return "BR_REPLY";
    case BR_DEAD_REPLY: return "BR_DEAD_REPLY";
    case BR_TRANSACTION_COMPLETE: return "BR_TRANSACTION_COMPLETE";
    case BR_INCREFS: return "BR_INCREFS";
    case BR_ACQUIRE: return "BR_ACQUIRE";
    case BR_RELEASE: return "BR_RELEASE";
    case BR_DECREFS: return "BR_DECREFS";
    case BR_DEAD_BINDER: return "BR_DEAD_BINDER";
    case BR_CLEAR_DEATH_NOTIFICATION_DONE: return "BR_CLEAR_DEATH_NOTIFICATION_DONE";
    case BR_FAILED_REPLY: return "BR_FAILED_REPLY";
    default: return "-";
    }
}

static void trace_argument_names(const KernelBinderTraceEvent *event, const char **first, const char **second) {
    *first = "arg0";
    *second = "arg1";
    switch (event->kind) {
    case KERNEL_BINDER_TRACE_QUEUE:
    case KERNEL_BINDER_TRACE_REPLY:
        *first = "data_bytes";
        *second = "offset_bytes";
        break;
    case KERNEL_BINDER_TRACE_DELIVER:
        if (event->result) {
            *first = "buffer";
            *second = "offsets";
        } else {
            *first = "ptr";
            *second = "cookie";
        }
        break;
    case KERNEL_BINDER_TRACE_NOTICE:
    case KERNEL_BINDER_TRACE_DEATH:
        *first = "ptr";
        *second = "cookie";
        break;
    case KERNEL_BINDER_TRACE_REF:
        *first = "strong";
        *second = "weak";
        break;
    case KERNEL_BINDER_TRACE_FREE:
        *first = "buffer";
        *second = "unused";
        break;
    default: break;
    }
}

char *kernel_binder_trace_render(Instance *instance, int events, size_t *length) {
    if (!length) return NULL;
    *length = 0;
    if (!instance || !instance->binder || !instance->processes) {
        char *out = malloc(sizeof("binder unavailable\n"));
        if (!out) return NULL;
        memcpy(out, "binder unavailable\n", sizeof("binder unavailable\n"));
        *length = sizeof("binder unavailable\n") - 1;
        return out;
    }
    KernelBinder *binder = instance->binder;
    KernelBinderTraceEvent *copy = events ? malloc(sizeof(*copy) * KERNEL_BINDER_TRACE_EVENTS) : NULL;
    if (events && !copy) return NULL;
    unsigned procs = 0, nodes = 0, refs = 0, notices = 0, threads = 0, tx = 0;
    struct {
        uint32_t id, queued, delivered, waiting, parked, loopers, outgoing, events, blocked_reply;
        uint32_t oldest_event_command;
        int32_t oldest_event_tid;
        uint64_t oldest_event_sequence;
        int32_t pid;
    } managers[KERNEL_BINDER_DOMAINS] = {0};
    struct {
        uint32_t slot, ring, sleeping, watched, fanouts, events_seen, waiters_signaled, scheduler_notifies;
        int32_t pid;
    } bells[32] = {0};
    struct {
        uint64_t sequence;
        uint32_t from, to, node, code, response_to;
        int32_t from_pid, from_tid, to_pid, to_tid;
        uint8_t state, one_way, buffer_live;
    } active_tx[KERNEL_BINDER_TRANSACTIONS] = {0};
    size_t bell_count = 0;
    size_t active_tx_count = 0;
    unsigned tx_state[4] = {0}, tx_buffer_live = 0, tx_responses = 0, tx_oneway = 0;
    unsigned payload_blocks = 0, async_used = 0, reserved = 0;
    uint32_t changed = 0;
    uint64_t next;
    uint64_t counts[KERNEL_BINDER_TRACE_FAIL + 1];
    int enabled;
    size_t count;
    lock(instance);
    enabled = binder->trace_enabled;
    next = binder->trace_next;
    memcpy(counts, binder->trace_counts, sizeof(counts));
    count = events && next < KERNEL_BINDER_TRACE_EVENTS ? (size_t)next :
            events ? KERNEL_BINDER_TRACE_EVENTS : 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t sequence = next - count + i + 1;
        copy[i] = binder->trace[(sequence - 1) % KERNEL_BINDER_TRACE_EVENTS];
    }
    for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i) {
        procs += binder->procs[i].pid != 0;
        async_used += binder->procs[i].async_used;
    }
    for (unsigned i = 0; i < BINDER_ARENA_BLOCKS; ++i) payload_blocks += binder->payload_used[i] != 0;
    for (unsigned i = 0; i < binder->nodes_used; ++i) {
        nodes += binder->nodes[i].pointer != 0; // dead nodes still held by clients occupy slots
        notices += binder->nodes[i].notice_sequence != 0;
    }
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) refs += binder->refs[i].proc != 0;
    for (unsigned i = 0; i < KERNEL_BINDER_THREADS; ++i) threads += binder->threads[i].proc != 0;
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        const KernelBinderTransaction *transaction = &binder->transactions[i];
        if (!transaction->state) continue;
        ++tx;
        if (transaction->state < 4) ++tx_state[transaction->state];
        tx_buffer_live += transaction->buffer_live != 0;
        tx_responses += transaction->response_to != 0;
        tx_oneway += transaction->one_way != 0;
        reserved += transaction->buffer_reserved != 0;
        active_tx[active_tx_count].sequence = transaction->sequence;
        active_tx[active_tx_count].from = transaction->from;
        active_tx[active_tx_count].to = transaction->to;
        active_tx[active_tx_count].node = transaction->node;
        active_tx[active_tx_count].code = transaction->code;
        active_tx[active_tx_count].response_to = transaction->response_to;
        active_tx[active_tx_count].from_pid = transaction->from ? binder->procs[transaction->from - 1].pid : 0;
        active_tx[active_tx_count].from_tid = transaction->from_tid;
        active_tx[active_tx_count].to_pid = transaction->to ? binder->procs[transaction->to - 1].pid : 0;
        active_tx[active_tx_count].to_tid = transaction->to_tid;
        active_tx[active_tx_count].state = transaction->state;
        active_tx[active_tx_count].one_way = transaction->one_way;
        active_tx[active_tx_count].buffer_live = transaction->buffer_live;
        ++active_tx_count;
    }
    for (unsigned d = 0; d < KERNEL_BINDER_DOMAINS; ++d) {
        managers[d].id = binder->managers[d];
        if (!managers[d].id) continue;
        managers[d].pid = binder->procs[managers[d].id - 1].pid;
        for (unsigned i = 0; i < KERNEL_BINDER_THREADS; ++i) {
            const KernelBinderThread *thread = &binder->threads[i];
            if (thread->proc != managers[d].id) continue;
            managers[d].waiting += thread->waiting != 0;
            managers[d].parked += thread->parked != 0;
            managers[d].loopers += thread->looper != 0;
            if (thread->looper && (pending_reply(binder, managers[d].id, thread->tid) ||
                                   awaiting_reply(binder, managers[d].id, thread->tid)))
                ++managers[d].blocked_reply;
        }
        for (unsigned i = 0; i < KERNEL_BINDER_EVENTS; ++i) {
            const KernelBinderEvent *event = &binder->events[i];
            if (event->proc != managers[d].id) continue;
            ++managers[d].events;
            if (!managers[d].oldest_event_sequence || event->sequence < managers[d].oldest_event_sequence) {
                managers[d].oldest_event_sequence = event->sequence;
                managers[d].oldest_event_command = event->command;
                managers[d].oldest_event_tid = event->tid;
            }
        }
        for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
            const KernelBinderTransaction *transaction = &binder->transactions[i];
            managers[d].queued += transaction->to == managers[d].id && transaction->state == TX_QUEUED;
            managers[d].delivered += transaction->to == managers[d].id && transaction->state == TX_DELIVERED;
            managers[d].outgoing += transaction->from == managers[d].id &&
                                     (transaction->state == TX_QUEUED || transaction->state == TX_DELIVERED) &&
                                     !transaction->response_to && !transaction->one_way;
        }
    }
    for (unsigned p = 0; p < KERNEL_BINDER_PROCS; ++p) changed += atomic_load(&binder->changed[p].in);
    if (instance->wake && instance->wake->area) {
        for (unsigned i = 0; i < KERNEL_WAKE_DOORBELLS && bell_count < sizeof(bells) / sizeof(bells[0]); ++i) {
            KernelWakeDoorbell *bell = &instance->wake->area->doorbells[i];
            int32_t pid = atomic_load(&bell->pid);
            if (!pid) continue;
            uint64_t word = 0;
            for (unsigned p = 0; p < KERNEL_BINDER_PROCS; ++p)
                word |= atomic_load(&binder->changed[p].watchers[i / 64]);
            bells[bell_count].slot = i;
            bells[bell_count].pid = pid;
            bells[bell_count].ring = atomic_load(&bell->ring);
            bells[bell_count].sleeping = atomic_load(&bell->sleeping);
            bells[bell_count].watched = (word >> (i % 64)) & 1;
            bells[bell_count].fanouts = atomic_load(&bell->fanouts);
            bells[bell_count].events_seen = atomic_load(&bell->events_seen);
            bells[bell_count].waiters_signaled = atomic_load(&bell->waiters_signaled);
            bells[bell_count].scheduler_notifies = atomic_load(&bell->scheduler_notifies);
            ++bell_count;
        }
    }
    unlock(instance);
    size_t capacity = 32768 + active_tx_count * 256 + count * 384;
    char *out = malloc(capacity);
    if (!out) return free(copy), NULL;
    int n = snprintf(out, capacity,
                     "enabled=%d next=%llu overwritten=%llu capacity=%u\n"
                     "procs=%u/%u nodes=%u/%u refs=%u/%u notices=%u threads=%u/%u tx=%u/%u\n",
                     enabled, (unsigned long long)next,
                     (unsigned long long)(next > KERNEL_BINDER_TRACE_EVENTS ? next - KERNEL_BINDER_TRACE_EVENTS : 0),
                     KERNEL_BINDER_TRACE_EVENTS, procs, KERNEL_BINDER_PROCS, nodes, KERNEL_BINDER_NODES,
                     refs, KERNEL_BINDER_REFS, notices, threads, KERNEL_BINDER_THREADS,
                     tx, KERNEL_BINDER_TRANSACTIONS);
    if (n < 0 || (size_t)n >= capacity) return free(copy), free(out), NULL;
    size_t used = (size_t)n;
    n = snprintf(out + used, capacity - used,
                 "tx_states=queued:%u delivered:%u replied:%u buffer_live:%u responses:%u oneway:%u\n",
                 tx_state[TX_QUEUED], tx_state[TX_DELIVERED], tx_state[TX_REPLIED],
                 tx_buffer_live, tx_responses, tx_oneway);
    if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
    used += (size_t)n;
    n = snprintf(out + used, capacity - used, "allocator=reserved:%u async_bytes:%u payload_blocks:%u/%u\n",
                 reserved, async_used, payload_blocks, BINDER_ARENA_BLOCKS);
    if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
    used += (size_t)n;
    n = snprintf(out + used, capacity - used, "changed=%u active_bells=%zu\n", changed, bell_count);
    if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
    used += (size_t)n;
    n = snprintf(out + used, capacity - used,
                 "total_queue=%llu total_deliver=%llu total_reply=%llu total_notice=%llu total_ref=%llu total_death=%llu total_fail=%llu\n",
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_QUEUE],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_DELIVER],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_REPLY],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_NOTICE],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_REF],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_DEATH],
                 (unsigned long long)counts[KERNEL_BINDER_TRACE_FAIL]);
    if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
    used += (size_t)n;
    for (unsigned d = 0; d < KERNEL_BINDER_DOMAINS; ++d) {
        n = snprintf(out + used, capacity - used,
                     "manager=%u proc=%u pid=%d loopers=%u waiting=%u parked=%u queued=%u delivered=%u outgoing=%u "
                     "events=%u blocked_reply=%u oldest_event=%llu:%d:%u\n",
                     d, managers[d].id, managers[d].pid, managers[d].loopers, managers[d].waiting, managers[d].parked,
                     managers[d].queued, managers[d].delivered, managers[d].outgoing,
                     managers[d].events, managers[d].blocked_reply,
                     (unsigned long long)managers[d].oldest_event_sequence,
                     managers[d].oldest_event_tid, managers[d].oldest_event_command);
        if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
        used += (size_t)n;
    }
    for (size_t i = 0; i < bell_count; ++i) {
        n = snprintf(out + used, capacity - used,
                     "bell=%u pid=%d ring=%u sleeping=%u binder_watch=%u fanouts=%u events=%u "
                     "waiters=%u sched_notify=%u\n",
                     bells[i].slot, bells[i].pid, bells[i].ring, bells[i].sleeping, bells[i].watched,
                     bells[i].fanouts, bells[i].events_seen, bells[i].waiters_signaled,
                     bells[i].scheduler_notifies);
        if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
        used += (size_t)n;
    }
    for (size_t i = 0; i < active_tx_count; ++i) {
        n = snprintf(out + used, capacity - used,
                     "active_tx=%llu state=%u from=%u:%d:%d to=%u:%d:%d node=%u code=%u response_to=%u one_way=%u buffer_live=%u\n",
                     (unsigned long long)active_tx[i].sequence, active_tx[i].state,
                     active_tx[i].from, active_tx[i].from_pid, active_tx[i].from_tid,
                     active_tx[i].to, active_tx[i].to_pid, active_tx[i].to_tid,
                     active_tx[i].node, active_tx[i].code, active_tx[i].response_to,
                     active_tx[i].one_way, active_tx[i].buffer_live);
        if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
        used += (size_t)n;
    }
    for (size_t i = 0; i < count; ++i) {
        const KernelBinderTraceEvent *event = &copy[i];
        uint32_t wire = event->kind == KERNEL_BINDER_TRACE_DELIVER && event->result
                            ? (uint32_t)event->result : event->code;
        const char *first, *second;
        trace_argument_names(event, &first, &second);
        n = snprintf(out + used, capacity - used,
                     "seq=%llu ns=%llu event=%s pid=%d tid=%d domain=%u proc=%u peer=%u peer_pid=%d "
                     "tx=%llu node=%u code=%u wire=%s result=%d %s=%llx %s=%llx\n",
                     (unsigned long long)event->sequence, (unsigned long long)event->time_ns,
                     trace_kind(event->kind), event->pid, event->tid, event->domain,
                     event->proc, event->peer, event->peer_pid,
                     (unsigned long long)event->transaction, event->node, event->code,
                     trace_command(wire), event->result,
                     first, (unsigned long long)event->pointer,
                     second, (unsigned long long)event->cookie);
        if (n < 0 || (size_t)n >= capacity - used) return free(copy), free(out), NULL;
        used += (size_t)n;
    }
    free(copy);
    *length = used;
    return out;
}

static int owned(const BinderFile *file) {
    return kernel_current && kernel_current->process->pid == file->pid;
}

static uint32_t binder_uid(void) { return kernel_current->cred.euid; }

static uint32_t word_size(uint32_t command) { return (command >> 16) & 0x3fff; }

static uint64_t align_buffer(uint64_t size) { return (size + 7) & ~(uint64_t)7; }

// Work lists (binder_state.h). References and list names are a kind in the top byte and a table
// index below; neither is ever 0.
enum { WORK_EVENT = 1, WORK_TX, WORK_NODE };
enum { LIST_PROC = 1, LIST_PROC_ASYNC, LIST_THREAD, LIST_INCOMING, LIST_NODE_ASYNC };
#define BINDER_REF(kind, index) ((uint32_t)(kind) << 24 | (uint32_t)(index))
#define BINDER_REF_KIND(ref) ((ref) >> 24)
#define BINDER_REF_INDEX(ref) ((ref) & 0xffffffu)
_Static_assert(KERNEL_BINDER_TRANSACTIONS <= 0xffffff && KERNEL_BINDER_NODES <= 0xffffff &&
               KERNEL_BINDER_EVENTS <= 0xffffff && KERNEL_BINDER_THREADS <= 0xffffff, "work references");
_Static_assert((KERNEL_BINDER_THREAD_BUCKETS & (KERNEL_BINDER_THREAD_BUCKETS - 1)) == 0, "thread hash");

static KernelBinderList *list_at(KernelBinder *binder, uint32_t list) {
    unsigned index = BINDER_REF_INDEX(list);
    switch (BINDER_REF_KIND(list)) {
    case LIST_PROC: return &binder->procs[index].todo;
    case LIST_PROC_ASYNC: return &binder->procs[index].async;
    case LIST_THREAD: return &binder->threads[index].todo;
    case LIST_INCOMING: return &binder->threads[index].incoming;
    default:
        assert(BINDER_REF_KIND(list) == LIST_NODE_ASYNC);
        return &binder->nodes[index].async;
    }
}

static KernelBinderLink *link_at(KernelBinder *binder, uint32_t ref) {
    unsigned index = BINDER_REF_INDEX(ref);
    switch (BINDER_REF_KIND(ref)) {
    case WORK_EVENT: return &binder->events[index].link;
    case WORK_TX: return &binder->transactions[index].link;
    default:
        assert(BINDER_REF_KIND(ref) == WORK_NODE);
        return &binder->nodes[index].link;
    }
}

static uint64_t work_sequence(const KernelBinder *binder, uint32_t ref) {
    unsigned index = BINDER_REF_INDEX(ref);
    switch (BINDER_REF_KIND(ref)) {
    case WORK_EVENT: return binder->events[index].sequence;
    case WORK_TX: return binder->transactions[index].sequence;
    default: return binder->nodes[index].notice_sequence;
    }
}

static void work_remove(KernelBinder *binder, uint32_t ref) {
    KernelBinderLink *link = link_at(binder, ref);
    if (!link->list) return;
    KernelBinderList *list = list_at(binder, link->list);
    if (link->prev) link_at(binder, link->prev)->next = link->next;
    else list->head = link->next;
    if (link->next) link_at(binder, link->next)->prev = link->prev;
    else list->tail = link->prev;
    *link = (KernelBinderLink){0};
}

// Work is appended with a sequence newer than any queued, so this is an append but where work
// keeps the place its sequence gives it (a thread's work handed to its process when it exits).
static void work_insert(KernelBinder *binder, uint32_t list_name, uint32_t ref) {
    KernelBinderLink *link = link_at(binder, ref);
    assert(!link->list);
    KernelBinderList *list = list_at(binder, list_name);
    uint64_t sequence = work_sequence(binder, ref);
    uint32_t after = list->tail;
    while (after && work_sequence(binder, after) > sequence) after = link_at(binder, after)->prev;
    link->list = list_name;
    link->prev = after;
    link->next = after ? link_at(binder, after)->next : list->head;
    if (link->next) link_at(binder, link->next)->prev = ref;
    else list->tail = ref;
    if (after) link_at(binder, after)->next = ref;
    else list->head = ref;
}

static uint32_t event_ref(const KernelBinder *binder, const KernelBinderEvent *event) {
    return BINDER_REF(WORK_EVENT, (uint32_t)(event - binder->events));
}

static uint32_t tx_ref(const KernelBinder *binder, const KernelBinderTransaction *tx) {
    return BINDER_REF(WORK_TX, (uint32_t)(tx - binder->transactions));
}

static uint32_t node_ref(const KernelBinder *binder, const KernelBinderNode *node) {
    return BINDER_REF(WORK_NODE, (uint32_t)(node - binder->nodes));
}

static uint32_t thread_list(const KernelBinder *binder, const KernelBinderThread *thread) {
    return BINDER_REF(LIST_THREAD, (uint32_t)(thread - binder->threads));
}

static uint32_t proc_list(uint32_t proc) { return BINDER_REF(LIST_PROC, proc - 1); }

static unsigned thread_bucket(uint32_t proc, int32_t tid) {
    uint32_t key = (uint32_t)tid * 2654435761u ^ proc * 40503u;
    return (key ^ key >> 16) & (KERNEL_BINDER_THREAD_BUCKETS - 1);
}

static KernelBinderThread *thread_of(KernelBinder *binder, uint32_t proc, int32_t tid, int create) {
    unsigned bucket = thread_bucket(proc, tid);
    for (uint32_t at = binder->thread_hash[bucket]; at; at = binder->threads[at - 1].hash_next) {
        KernelBinderThread *thread = &binder->threads[at - 1];
        if (thread->proc == proc && thread->tid == tid) return thread;
    }
    if (!create) return NULL;
    uint32_t slot = binder->thread_free;
    if (slot) binder->thread_free = binder->threads[slot - 1].hash_next;
    else if (binder->threads_used < KERNEL_BINDER_THREADS) slot = ++binder->threads_used;
    if (!slot) {
        record_limit(kernel_current, POOL_BINDER_THREADS, KERNEL_BINDER_THREADS, KERNEL_BINDER_THREADS, 1, -LINUX_ENOSPC);
        return NULL;
    }
    KernelBinderThread *thread = &binder->threads[slot - 1];
    *thread = (KernelBinderThread){.proc = proc, .tid = tid, .hash_next = binder->thread_hash[bucket]};
    binder->thread_hash[bucket] = slot;
    return thread;
}

static void set_waiting(KernelBinder *binder, KernelBinderThread *thread, uint8_t waiting) {
    if (thread->waiting == waiting) return;
    KernelBinderProc *proc = &binder->procs[thread->proc - 1];
    if (waiting) ++proc->waiting_threads;
    else if (proc->waiting_threads) --proc->waiting_threads;
    thread->waiting = waiting;
}

// The caller has emptied its lists. Transactions it sent no longer count against it.
static void thread_release(KernelBinder *binder, KernelBinderThread *thread) {
    assert(!thread->todo.head && !thread->incoming.head);
    uint32_t slot = (uint32_t)(thread - binder->threads) + 1;
    unsigned bucket = thread_bucket(thread->proc, thread->tid);
    uint32_t *at = &binder->thread_hash[bucket];
    while (*at != slot) at = &binder->threads[*at - 1].hash_next;
    *at = thread->hash_next;
    set_waiting(binder, thread, 0);
    if (thread->outgoing)
        for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i)
            if (binder->transactions[i].from_thread == slot) binder->transactions[i].from_thread = 0;
    *thread = (KernelBinderThread){.hash_next = binder->thread_free};
    binder->thread_free = slot;
}

static void free_event(KernelBinder *binder, KernelBinderEvent *event) {
    work_remove(binder, event_ref(binder, event));
    *event = (KernelBinderEvent){.link.next = binder->event_free};
    binder->event_free = (uint32_t)(event - binder->events) + 1;
}

static int post(KernelBinder *binder, uint32_t proc, int32_t tid, uint32_t command, uint64_t ptr, uint64_t cookie) {
    KernelBinderThread *thread = tid ? thread_of(binder, proc, tid, 1) : NULL;
    uint32_t slot = 0;
    if (!tid || thread) {
        slot = binder->event_free;
        if (slot) binder->event_free = binder->events[slot - 1].link.next;
        else if (binder->events_used < KERNEL_BINDER_EVENTS) slot = ++binder->events_used;
        else record_limit(kernel_current, POOL_BINDER_EVENTS, KERNEL_BINDER_EVENTS, KERNEL_BINDER_EVENTS, 1, -LINUX_ENOSPC);
    }
    if (!slot) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, proc, 0, 0, command, -LINUX_ENOSPC, 0, ptr, cookie);
        return -LINUX_ENOSPC;
    }
    KernelBinderEvent *event = &binder->events[slot - 1];
    wake_proc(binder, proc);
    *event = (KernelBinderEvent){
        .proc = proc, .command = command, .tid = tid, .sequence = ++binder->sequence,
        .pointer = ptr, .cookie = cookie,
    };
    work_insert(binder, thread ? thread_list(binder, thread) : proc_list(proc), event_ref(binder, event));
    return 0;
}

static KernelBinderRef *find_ref(KernelBinder *binder, uint32_t proc, uint32_t node) {
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i)
        if (binder->refs[i].proc == proc && binder->refs[i].node == node) return &binder->refs[i];
    return NULL;
}

static KernelBinderDeath *new_death(KernelBinder *binder) {
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i)
        if (!binder->deaths[i].proc) return &binder->deaths[i];
    record_limit(kernel_current, POOL_BINDER_DEATHS, KERNEL_BINDER_REFS, KERNEL_BINDER_REFS, 1, -LINUX_ENOSPC);
    return NULL;
}

static int queue_death(KernelBinder *binder, KernelBinderDeath *death) {
    if (death->state != DEATH_ARMED) return 0;
    uint32_t id = (uint32_t)(death - binder->deaths + 1);
    int error = post(binder, death->proc, 0, BR_DEAD_BINDER, death->cookie, id);
    if (!error) {
        death->state = DEATH_QUEUED;
        trace_event(binder, KERNEL_BINDER_TRACE_DEATH, death->proc, 0, death->node,
                    BR_DEAD_BINDER, 0, 0, 0, death->cookie);
    }
    return error;
}

static int queue_clear_death(KernelBinder *binder, KernelBinderDeath *death, int32_t tid) {
    uint32_t id = (uint32_t)(death - binder->deaths + 1);
    int error = post(binder, death->proc, tid, BR_CLEAR_DEATH_NOTIFICATION_DONE, death->cookie, id);
    if (!error) death->state = DEATH_CLEAR_QUEUED;
    return error;
}

static int find_node(KernelBinder *binder, uint32_t owner, const BinderObject *object) {
    unsigned available = 0;
    for (unsigned i = 0; i < binder->nodes_used; ++i) {
        const KernelBinderNode *node = &binder->nodes[i];
        if (node->owner == owner && node->pointer == object->value)
            return node->cookie == object->cookie ? (int)i + 1 : -LINUX_EINVAL;
        if (!node->owner && !node->pointer && !available) available = i + 1;
    }
    if (!available && binder->nodes_used < KERNEL_BINDER_NODES) available = ++binder->nodes_used;
    if (available) {
        binder->nodes[available - 1] = (KernelBinderNode){
            .owner = owner, .flags = object->flags, .pointer = object->value, .cookie = object->cookie,
            .generation = ++binder->node_generation,
        };
    }
    if (available) return (int)available;
    record_limit(kernel_current, POOL_BINDER_NODES, KERNEL_BINDER_NODES, KERNEL_BINDER_NODES, 1, -LINUX_ENOSPC);
    return -LINUX_ENOSPC;
}

// The owner takes one userspace reference per kind, regardless of how many
// processes or transaction buffers hold the node. An acknowledgment keeps the
// corresponding notification alive until the owner has actually taken the ref.
static unsigned node_interest(const KernelBinderNode *node) {
    unsigned interest = node->strong_refs || (node->notices & NODE_PENDING_STRONG) ? NODE_HAS_STRONG : 0;
    if (interest || node->weak_refs || (node->notices & NODE_PENDING_WEAK)) interest |= NODE_HAS_WEAK;
    return interest;
}

static void notice_dequeue(KernelBinder *binder, KernelBinderNode *node) {
    work_remove(binder, node_ref(binder, node));
    node->notice_sequence = 0;
    node->notice_tid = 0;
}

// A notice goes to the thread that exported the node (tid), else to its owner's process todo.
static void notice_queue(KernelBinder *binder, KernelBinderNode *node, int32_t tid) {
    KernelBinderThread *thread = tid ? thread_of(binder, node->owner, tid, 1) : NULL;
    work_remove(binder, node_ref(binder, node));
    node->notice_sequence = ++binder->sequence;
    node->notice_tid = thread ? tid : 0; // no thread slot left: the process takes it
    work_insert(binder, thread ? thread_list(binder, thread) : proc_list(node->owner), node_ref(binder, node));
}

static void update_node(KernelBinder *binder, KernelBinderNode *node, int32_t tid) {
    unsigned interest = node_interest(node);
    if (!interest && (!node->owner || !node->notices)) {
        assert(!node->async.head); // each queued one-way call holds its target node
        notice_dequeue(binder, node);
        *node = (KernelBinderNode){0};
        return;
    }
    if (!node->owner) {
        notice_dequeue(binder, node);
        return;
    }
    if (interest == (node->notices & (NODE_HAS_WEAK | NODE_HAS_STRONG))) {
        notice_dequeue(binder, node);
        return;
    }
    if (!node->notice_sequence || (tid && !node->notice_tid)) {
        wake_proc(binder, node->owner);
        notice_queue(binder, node, tid);
        if (kernel_current && kernel_current->record.log)
            record_ipc(kernel_current, REC_BINDER_NOTICE_QUEUE, node->generation, node->notice_sequence,
                       0, binder->procs[node->owner - 1].pid, node->notice_tid, interest, 0, 0);
    }
}

static void change_local_ref(KernelBinder *binder, KernelBinderNode *node, int strong, int add, int32_t tid) {
    uint32_t *count = strong ? &node->strong_refs : &node->weak_refs;
    if (add) ++*count;
    else if (*count) --*count;
    update_node(binder, node, tid);
}

static int increment_ref(KernelBinder *binder, KernelBinderRef *ref, int strong, int32_t tid) {
    KernelBinderNode *node = &binder->nodes[ref->node - 1];
    uint32_t *count = strong ? &ref->strong : &ref->weak;
    if (*count == UINT32_MAX) return -LINUX_EOVERFLOW;
    if (strong && !*count) {
        if (!node->strong_refs && !tid) return -LINUX_EINVAL;
        ++node->strong_refs;
    }
    ++*count;
    update_node(binder, node, tid);
    return 0;
}

static int take_ref(KernelBinder *binder, uint32_t proc, uint32_t id, int strong, int32_t tid) {
    KernelBinderRef *ref = find_ref(binder, proc, id);
    if (ref) return increment_ref(binder, ref, strong, tid);
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) {
        ref = &binder->refs[i];
        if (ref->proc) continue;
        KernelBinderNode *node = &binder->nodes[id - 1];
        if (!node->owner || (strong && !node->strong_refs && !tid)) return -LINUX_EINVAL;
        *ref = (KernelBinderRef){.proc = proc, .node = id};
        ++node->weak_refs; // each handle, including a strong-only handle, holds the node weakly
        return increment_ref(binder, ref, strong, tid);
    }
    record_limit(kernel_current, POOL_BINDER_REFS, KERNEL_BINDER_REFS, KERNEL_BINDER_REFS, 1, -LINUX_ENOSPC);
    return -LINUX_ENOSPC;
}

static void remove_ref(KernelBinder *binder, KernelBinderRef *ref) {
    KernelBinderNode *node = &binder->nodes[ref->node - 1];
    if (ref->death) {
        KernelBinderDeath *death = &binder->deaths[ref->death - 1];
        if (death->state == DEATH_ARMED) *death = (KernelBinderDeath){0};
        else death->orphan = 1;
    }
    if (ref->strong) --node->strong_refs;
    --node->weak_refs;
    *ref = (KernelBinderRef){0};
    update_node(binder, node, 0);
}

static void decrement_ref(KernelBinder *binder, KernelBinderRef *ref, int strong) {
    uint32_t *count = strong ? &ref->strong : &ref->weak;
    if (!*count) return;
    KernelBinderNode *node = &binder->nodes[ref->node - 1];
    if (!--*count && strong) --node->strong_refs;
    if (!ref->strong && !ref->weak) remove_ref(binder, ref);
    else update_node(binder, node, 0);
}

static KernelBinderNode *lookup_node(KernelBinder *binder, uint32_t owner, uint64_t pointer, uint64_t cookie) {
    for (unsigned i = 0; i < binder->nodes_used; ++i) {
        KernelBinderNode *node = &binder->nodes[i];
        if (node->owner == owner && node->pointer == pointer && node->cookie == cookie) return node;
    }
    return NULL;
}

// The calling process's descriptors and mounts, where a file is taken from or installed.
static KernelFilePlace file_place(Instance *instance, GuestSockets *sockets) {
    KernelTask *task = kernel_current;
    const GuestSockets *own = task->process->sockets;
    *sockets = own ? *own : (GuestSockets){0};
    sockets->files = kernel_task_files(task)->table;
    sockets->kernel_files = kernel_task_files(task);
    return (KernelFilePlace){.instance = instance, .sockets = sockets, .unix_view = instance->unix_sockets};
}

// The descriptors a transaction being sent carries, from its parcel (queue_transaction) until
// their files are the transaction's (commit_transaction): the sender's own, on its stack.
typedef struct {
    uint32_t slot;      // the transaction's, plus one; 0: nothing waits for its files
    uint64_t token;     // its sequence while it is TX_TAKING
    uint64_t parent;    // a reply's request, by its sequence
    unsigned count, taken;
    struct {
        int32_t fd;
        uint32_t offset;
        uint8_t array;
    } wanted[KERNEL_BINDER_FDS];
    KernelFileRight rights[KERNEL_BINDER_FDS]; // the first `taken`: held by this thread
} BinderSend;

// A descriptor the transaction carries: noted under the lock, taken once the lock is let go of.
static int note_fd(BinderSend *send, uint32_t offset, int fd, int array) {
    if (send->count == KERNEL_BINDER_FDS) return -LINUX_EMFILE;
    send->wanted[send->count].fd = fd;
    send->wanted[send->count].offset = offset;
    send->wanted[send->count++].array = (uint8_t)!!array;
    return 0;
}

// Takes the noted descriptors' files, as SCM_RIGHTS would carry them: each is taken from the
// sender now and held for the transaction (Linux's binder_translate_fd takes the struct file).
// Without the lock. 0, or the first one's error, with those before it still held (send->taken).
static int take_files(BinderFile *file, BinderSend *send) {
    Instance *instance = file->instance;
    GuestSockets sockets;
    const KernelFilePlace place = file_place(instance, &sockets);
    for (; send->taken < send->count; ++send->taken) {
        GuestFileDescription *description = guest_fd_acquire(sockets.files, send->wanted[send->taken].fd);
        if (!description) return -LINUX_EBADF;
        KernelFileRight *right = &send->rights[send->taken];
        int keep;
        int status = kernel_file_right_take(&place, description, right, &keep);
        if (!status) {
            status = kernel_file_right_hold(instance, right);
            if (status) kernel_file_right_untake(instance, right);
        }
        guest_file_release(description);
        if (status) return status;
    }
    return 0;
}

// Lets go of the files the send still holds: those of a transaction that was not queued.
static void drop_files(BinderFile *file, BinderSend *send) {
    while (send->taken) kernel_file_right_release(file->instance, &send->rights[--send->taken]);
}

static int translate_object(BinderFile *file, KernelBinderTransaction *tx, BinderObject *object, uint32_t offset,
                            int accept_fds, BinderSend *send) {
    KernelBinder *binder = file->instance->binder;
    uint32_t id;
    int weak, exported = 0;
    switch (object->type) {
    case BINDER_TYPE_BINDER: case BINDER_TYPE_WEAK_BINDER: {
        if (!object->value) return object->cookie ? -LINUX_EINVAL : 0;
        weak = object->type == BINDER_TYPE_WEAK_BINDER;
        int found = find_node(binder, tx->from, object);
        if (found < 0) return found;
        id = (uint32_t)found;
        exported = 1;
        break;
    }
    case BINDER_TYPE_HANDLE: case BINDER_TYPE_WEAK_HANDLE: {
        weak = object->type == BINDER_TYPE_WEAK_HANDLE;
        id = (uint32_t)object->value;
        KernelBinderRef *ref = find_ref(binder, tx->from, id);
        if (!ref || (!weak && !ref->strong)) return -LINUX_EINVAL;
        break;
    }
    case BINDER_TYPE_FD:
        return accept_fds ? note_fd(send, offset, (int32_t)object->value, 0) : -LINUX_EPERM;
    default:
        return -LINUX_EOPNOTSUPP;
    }
    if (!id) return -LINUX_EINVAL;
    KernelBinderNode *node = &binder->nodes[id - 1];
    if (!node->owner) return -LINUX_EPIPE;
    if (exported || node->owner != tx->to) {
        // A new node must be pinned by its exporting thread before this
        // thread observes transaction completion and lets its Parcel go.
        int error = take_ref(binder, tx->to, id, !weak, exported ? tx->from_tid : 0);
        if (error) {
            update_node(binder, node, 0);
            return error;
        }
        object->type = weak ? BINDER_TYPE_WEAK_HANDLE : BINDER_TYPE_HANDLE;
        object->value = id;
        object->cookie = 0;
    } else {
        change_local_ref(binder, node, !weak, 1, 0);
        object->type = weak ? BINDER_TYPE_WEAK_BINDER : BINDER_TYPE_BINDER;
        object->value = node->pointer;
        object->cookie = node->cookie;
    }
    return 0;
}

// The newest synchronous request delivered to the thread and not yet answered: the top of its
// transaction stack.
static KernelBinderTransaction *pending_reply(KernelBinder *binder, uint32_t proc, int32_t tid) {
    const KernelBinderThread *thread = thread_of(binder, proc, tid, 0);
    if (!thread || !thread->incoming.tail) return NULL;
    return &binder->transactions[BINDER_REF_INDEX(thread->incoming.tail)];
}

static int sync_request(const KernelBinderTransaction *tx) { return !tx->one_way && !tx->response_to; }

// Sent and not yet answered or ended: on a list, with its receiver, or between the two.
static int in_flight(uint8_t state) { return state == TX_QUEUED || state == TX_INSTALLING || state == TX_DELIVERED; }

// One-way calls to a node, or to the context manager's handle, wait in its asynchronous queue
// while another one is queued or its buffer is live (Linux's has_async_transaction): the node's,
// or the target process's for the context manager (tx->node 0). Chosen by tx->node, not by
// whether a node's address is NULL, which an element of the table never is.
static uint8_t *async_busy(KernelBinder *binder, const KernelBinderTransaction *tx) {
    return tx->node ? &binder->nodes[tx->node - 1].async_busy : &binder->procs[tx->to - 1].async_busy;
}

static KernelBinderList *async_queue(KernelBinder *binder, const KernelBinderTransaction *tx) {
    return tx->node ? &binder->nodes[tx->node - 1].async : &binder->procs[tx->to - 1].async;
}

static void queue_work(KernelBinder *binder, KernelBinderTransaction *tx) {
    uint32_t ref = tx_ref(binder, tx);
    if (tx->to_tid) {
        KernelBinderThread *thread = thread_of(binder, tx->to, tx->to_tid, 0);
        assert(thread); // queue_transaction made it
        work_insert(binder, thread_list(binder, thread), ref);
        return;
    }
    // The one that keeps the queue busy goes back where it was (a delivery that did not end).
    if (tx->one_way && !tx->async_holder) {
        uint8_t *busy = async_busy(binder, tx);
        if (*busy) {
            uint32_t list = tx->node ? BINDER_REF(LIST_NODE_ASYNC, tx->node - 1) : BINDER_REF(LIST_PROC_ASYNC, tx->to - 1);
            work_insert(binder, list, ref);
            return;
        }
        *busy = 1;
        tx->async_holder = 1;
    }
    work_insert(binder, proc_list(tx->to), ref);
}

// The one-way call that kept its target's queue busy is gone: the next one goes to the end of the
// process's todo, as binder_free_buf moves the head of async_todo.
static void async_release(KernelBinder *binder, KernelBinderTransaction *tx) {
    KernelBinderProc *proc = &binder->procs[tx->to - 1];
    uint32_t next = async_queue(binder, tx)->head;
    tx->async_holder = 0;
    if (!next) {
        *async_busy(binder, tx) = 0;
        return;
    }
    work_remove(binder, next);
    KernelBinderTransaction *successor = &binder->transactions[BINDER_REF_INDEX(next)];
    successor->async_holder = 1;
    KernelBinderLink *link = &successor->link;
    KernelBinderList *todo = &proc->todo;
    // Appended, not placed by its sequence: Linux's order is the order the buffers are freed.
    link->list = proc_list(tx->to);
    link->prev = todo->tail;
    link->next = 0;
    if (todo->tail) link_at(binder, todo->tail)->next = next;
    else todo->head = next;
    todo->tail = next;
    wake_proc(binder, tx->to);
}

static void transaction_state(KernelBinder *binder, KernelBinderTransaction *tx, uint8_t state) {
    uint32_t index = (uint32_t)(tx - binder->transactions);
    uint64_t bit = UINT64_C(1) << (index & 63);
    // The Binder lock serializes the lifetime of each transaction slot.
    // Never follow a retained buffer after its synchronous reply has completed.
    _Static_assert((unsigned)KERNEL_BINDER_TRANSACTIONS <= RECORD_DELIVERIES, "recording capacity");
    if (kernel_current && kernel_current->process && kernel_current->process->instance &&
        kernel_current->process->instance->record && kernel_current->process->instance->binder == binder) {
        KernelRecording *log = kernel_current->process->instance->record;
        RecordSlot *slot = &log->deliveries[index];
        if (state == TX_DELIVERED && !tx->response_to && !tx->one_way && kernel_current->record.log) {
            RecordEvent event = kernel_current->record.current;
            event.kind = REC_BINDER_DELIVER;
            event.transaction = tx->sequence;
            event.time = host_clock_monotonic_ns();
            uint64_t n = __atomic_load_n(&slot->version, __ATOMIC_RELAXED) / 2 + 1;
            if (record_publish(slot, n, &event))
                __atomic_store_n(&slot->owner, tx->sequence, __ATOMIC_RELEASE);
            else
                __atomic_fetch_add(&log->dropped_states, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&slot->owner, 0, __ATOMIC_RELEASE);
        }
    }
    uint8_t old = tx->state;
    work_remove(binder, tx_ref(binder, tx));
    if (sync_request(tx) && tx->from_thread && in_flight(old) != in_flight(state)) {
        KernelBinderThread *sender = &binder->threads[tx->from_thread - 1];
        if (in_flight(state)) ++sender->outgoing;
        else {
            if (sender->outgoing) --sender->outgoing;
            tx->from_thread = 0;
        }
    }
    tx->state = state;
    if (state) binder->transaction_live[index / 64] |= bit;
    else binder->transaction_live[index / 64] &= ~bit;
    if (!state && tx->async_holder) async_release(binder, tx);
    if (state == TX_QUEUED) {
        queue_work(binder, tx);
    } else if (state == TX_DELIVERED && sync_request(tx)) {
        KernelBinderThread *thread = thread_of(binder, tx->to, tx->to_tid, 0);
        assert(thread); // the reader's own (read_available)
        if (thread) work_insert(binder, BINDER_REF(LIST_INCOMING, (uint32_t)(thread - binder->threads)), tx_ref(binder, tx));
    } else if (!state && tx->fd_count) {
        // It ended with files in flight: they are all that is left of it, and its slot is not
        // free until they are let go of, after the lock (drain_retired).
        uint8_t count = tx->fd_count;
        memset(tx, 0, offsetof(KernelBinderTransaction, fds));
        tx->fd_count = count;
        tx->state = TX_RETIRED;
        tx->link.next = binder->retired;
        binder->retired = index + 1;
        binder->transaction_live[index / 64] |= bit;
    }
}

static unsigned next_transaction(const KernelBinder *binder, unsigned start) {
    for (unsigned word = start / 64; word < (KERNEL_BINDER_TRANSACTIONS + 63) / 64; ++word) {
        uint64_t bits = binder->transaction_live[word] & (UINT64_MAX << (start & 63));
        if (bits) return word * 64 + (unsigned)__builtin_ctzll(bits);
        start = (word + 1) * 64;
    }
    return KERNEL_BINDER_TRANSACTIONS;
}

static void finish_request(KernelBinder *binder, KernelBinderTransaction *tx) {
    transaction_state(binder, tx, tx->buffer_live ? TX_REPLIED : 0);
}

static void fail_pending_reply(KernelBinder *binder, KernelBinderTransaction *pending) {
    if (!pending) return;
    if (pending->from) post(binder, pending->from, pending->from_tid, BR_FAILED_REPLY, 0, 0);
    finish_request(binder, pending);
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

static unsigned char *transaction_payload(KernelBinder *binder, const KernelBinderTransaction *tx) {
    return binder->payloads + (size_t)tx->payload_block * HOST_BINDER_ARENA_BLOCK;
}

static int allocate_payload(KernelBinder *binder, KernelBinderTransaction *tx, uint64_t length) {
    uint32_t needed = (uint32_t)((length ? length : 8) + HOST_BINDER_ARENA_BLOCK - 1) / HOST_BINDER_ARENA_BLOCK;
    if (needed > BINDER_ARENA_BLOCKS) return -LINUX_ENOSPC;
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint32_t at = pass ? 0 : binder->payload_hint;
        // A free extent may straddle the hint after another buffer was freed.
        uint32_t end = BINDER_ARENA_BLOCKS;
        while (at + needed <= end) {
            uint32_t occupied = 0;
            while (occupied < needed && !binder->payload_used[at + occupied]) ++occupied;
            if (occupied == needed) {
                memset(binder->payload_used + at, 1, needed);
                tx->payload_block = at;
                tx->payload_blocks = (uint16_t)needed;
                binder->payload_hint = at + needed == BINDER_ARENA_BLOCKS ? 0 : at + needed;
                return 0;
            }
            at += occupied + 1;
        }
    }
    return -LINUX_ENOSPC;
}

static void release_payload(KernelBinder *binder, KernelBinderTransaction *tx) {
    if (!tx->payload_blocks) return;
    memset(binder->payload_used + tx->payload_block, 0, tx->payload_blocks);
    tx->payload_blocks = 0;
}

static void release_allocation(KernelBinder *binder, KernelBinderTransaction *tx) {
    release_payload(binder, tx);
    if (tx->async_charge) {
        KernelBinderProc *target = &binder->procs[tx->to - 1];
        target->async_used -= tx->async_charge;
        tx->async_charge = 0;
    }
}

static uint64_t parcel_offset(KernelBinder *binder, const KernelBinderTransaction *tx, uint64_t index) {
    uint64_t offset;
    memcpy(&offset, transaction_payload(binder, tx) + align_buffer(tx->data_size) + index * sizeof(offset), sizeof(offset));
    return offset;
}

// Transactions own the references in the translated portion of their buffer,
// independent of the receiving application's BC_* reference counts.
static void release_buffer_refs(KernelBinder *binder, KernelBinderTransaction *tx) {
    unsigned char *payload = transaction_payload(binder, tx);
    for (uint32_t i = 0; i < tx->translated_objects; ++i) {
        BinderObject object;
        memcpy(&object, payload + parcel_offset(binder, tx, i), sizeof(object));
        if (object.type == BINDER_TYPE_HANDLE || object.type == BINDER_TYPE_WEAK_HANDLE) {
            KernelBinderRef *ref = find_ref(binder, tx->to, (uint32_t)object.value);
            if (ref) decrement_ref(binder, ref, object.type == BINDER_TYPE_HANDLE);
        } else if ((object.type == BINDER_TYPE_BINDER || object.type == BINDER_TYPE_WEAK_BINDER) && object.value) {
            KernelBinderNode *node = lookup_node(binder, tx->to, object.value, object.cookie);
            if (node) change_local_ref(binder, node, object.type == BINDER_TYPE_BINDER, 0, 0);
        }
    }
    tx->translated_objects = 0;
    if (tx->target_held) {
        tx->target_held = 0;
        assert(tx->node); // held only on a node (the transaction's send)
        change_local_ref(binder, &binder->nodes[tx->node - 1], 1, 0, 0);
    }
}

static int buffer_at(KernelBinder *binder, const KernelBinderTransaction *tx, uint64_t index, BinderBuffer *buffer) {
    uint64_t where = parcel_offset(binder, tx, index);
    if (where > tx->data_size || tx->data_size - where < sizeof(*buffer)) return -LINUX_EINVAL;
    memcpy(buffer, transaction_payload(binder, tx) + where, sizeof(*buffer));
    return buffer->type == BINDER_TYPE_PTR ? 0 : -LINUX_EINVAL;
}

// The receiver may fix up the preceding buffer, or resume at an ancestor
// after the slot that linked the last child. This prevents overlapping fixups.
static int validate_parent(KernelBinder *binder, const KernelBinderTransaction *tx, const BinderBuffer *buffer, uint64_t index,
                           uint64_t last) {
    if (buffer->parent >= index) return -LINUX_EINVAL;
    uint64_t minimum = 0;
    while (last != buffer->parent) {
        BinderBuffer previous;
        if (last >= index || buffer_at(binder, tx, last, &previous) || !(previous.flags & BINDER_BUFFER_HAS_PARENT))
            return -LINUX_EINVAL;
        minimum = previous.parent_offset + sizeof(uint64_t);
        last = previous.parent;
    }
    BinderBuffer parent;
    if (buffer_at(binder, tx, last, &parent) || buffer->parent_offset < minimum ||
        buffer->parent_offset > parent.length || parent.length - buffer->parent_offset < sizeof(uint64_t))
        return -LINUX_EINVAL;
    return 0;
}

static int copy_buffer(KernelBinder *binder, KernelBinderTransaction *tx, const GuestMemory *memory, uint64_t index, uint64_t offset,
                       uint64_t last, uint64_t *next, uint64_t limit) {
    BinderBuffer buffer;
    unsigned char *payload = transaction_payload(binder, tx);
    memcpy(&buffer, payload + offset, sizeof(buffer));
    if ((buffer.flags & ~BINDER_BUFFER_HAS_PARENT) || buffer.length > limit - *next ||
        align_buffer(buffer.length) > limit - *next)
        return -LINUX_EINVAL;
    if ((buffer.flags & BINDER_BUFFER_HAS_PARENT) && validate_parent(binder, tx, &buffer, index, last))
        return -LINUX_EINVAL;
    if (buffer.length && guest_copy_in(memory, buffer.buffer, payload + *next, (size_t)buffer.length))
        return -LINUX_EFAULT;
    buffer.buffer = *next; // a relative offset, patched to the receiver's mapping when delivered
    *next += align_buffer(buffer.length);
    memcpy(payload + offset, &buffer, sizeof(buffer));
    return 0;
}

static int copy_fd_array(BinderFile *file, KernelBinderTransaction *tx, uint64_t index, uint64_t offset,
                         int accept_fds, BinderSend *send) {
    BinderFdArray array;
    KernelBinder *binder = file->instance->binder;
    unsigned char *payload = transaction_payload(binder, tx);
    memcpy(&array, payload + offset, sizeof(array));
    if (!accept_fds) return -LINUX_EPERM;
    if (array.parent >= index || (array.parent_offset & 3)) return -LINUX_EINVAL;
    BinderBuffer parent;
    if (buffer_at(binder, tx, array.parent, &parent) || array.parent_offset > parent.length ||
        array.num_fds > (parent.length - array.parent_offset) / sizeof(int32_t) ||
        array.num_fds > (uint64_t)(KERNEL_BINDER_FDS - send->count))
        return -LINUX_EINVAL;
    uint64_t at = parent.buffer + array.parent_offset;
    if (at > KERNEL_BINDER_PAYLOAD || array.num_fds > (KERNEL_BINDER_PAYLOAD - at) / sizeof(int32_t))
        return -LINUX_EINVAL;
    for (uint64_t i = 0; i < array.num_fds; ++i) {
        int32_t fd;
        uint32_t position = (uint32_t)(at + i * sizeof(fd));
        memcpy(&fd, payload + position, sizeof(fd));
        int error = note_fd(send, position, fd, 1);
        if (error) return error;
    }
    return 0;
}

static int finish_send(BinderFile *file, KernelBinderTransaction *tx, KernelBinderTransaction *pending, int reply,
                       int error, BinderSend *send);

// Parses and translates the transaction into a slot and, unless it carries descriptors, queues
// it. With descriptors it is left TX_TAKING and send->slot says so: the caller takes their files
// without the lock (take_files) and then ends the send (commit_transaction).
static int queue_transaction(BinderFile *file, const GuestMemory *memory, const BinderTransaction *data, int reply,
                             uint64_t extra, BinderSend *send) {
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
    } else {
        KernelBinderRef *ref = find_ref(binder, file->id, target);
        if (ref && ref->strong) {
            KernelBinderNode *dest = &binder->nodes[target - 1];
            to = dest->owner;
            node = target;
            accept_fds = (dest->flags & FLAT_ACCEPTS_FDS) != 0;
        }
    }
    if (!to || !(binder->procs[to - 1].flags & PROC_MAPPED)) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, to, node, data->code,
                    -LINUX_ESRCH, 0, 0, 0);
        if (reply && pending) finish_request(binder, pending);
        return post(binder, file->id, tid, BR_DEAD_REPLY, 0, 0);
    }
    if (data->data_size > KERNEL_BINDER_PAYLOAD ||
        data->offsets_size > KERNEL_BINDER_PAYLOAD - align_buffer(data->data_size) ||
        data->offsets_size % sizeof(uint64_t) || extra % sizeof(uint64_t) ||
        extra > KERNEL_BINDER_PAYLOAD - align_buffer(data->data_size) - data->offsets_size) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, to, node, data->code,
                    -LINUX_EINVAL, 0, data->data_size, data->offsets_size);
        if (reply) fail_pending_reply(binder, pending);
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    }
    uint64_t padded = align_buffer(data->data_size);
    KernelBinderTransaction *tx = NULL;
    for (unsigned word = 0; word < (KERNEL_BINDER_TRANSACTIONS + 63) / 64 && !tx; ++word) {
        uint64_t free = ~binder->transaction_live[word];
        if (!free) continue;
        unsigned index = word * 64 + (unsigned)__builtin_ctzll(free);
        if (index < KERNEL_BINDER_TRANSACTIONS) tx = &binder->transactions[index];
    }
    if (!tx) {
        record_limit(kernel_current, POOL_BINDER_TX, KERNEL_BINDER_TRANSACTIONS, KERNEL_BINDER_TRANSACTIONS,
                     1, -LINUX_ENOSPC);
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, to, node, data->code,
                    -LINUX_ENOSPC, 0, 0, 0);
        if (reply) fail_pending_reply(binder, pending);
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    }
    memset(tx, 0, sizeof(*tx));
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
    uint64_t size = buffer_size(tx);
    KernelBinderProc *receiver = &binder->procs[to - 1];
    uint64_t at = buffer_offset(binder, to, receiver->mapped_size, size);
    uint64_t charge = size + 104; // Linux's async quota also accounts for the binder_buffer record.
    int quota = tx->one_way && (receiver->async_used > receiver->mapped_size / 2 ||
                charge > receiver->mapped_size / 2 - receiver->async_used);
    if (at == UINT64_MAX || quota || allocate_payload(binder, tx, size)) {
        if (kernel_current && kernel_current->record.log) {
            uint64_t used = 0;
            if (at == UINT64_MAX) {
                for (unsigned i = next_transaction(binder, 0); i < KERNEL_BINDER_TRANSACTIONS;
                     i = next_transaction(binder, i + 1)) {
                    KernelBinderTransaction *other = &binder->transactions[i];
                    if (other->buffer_reserved && other->to == to) used += buffer_size(other);
                }
                record_limit(kernel_current, POOL_BINDER_MAP, used, receiver->mapped_size, size, -LINUX_ENOSPC);
            } else if (quota) {
                record_limit(kernel_current, POOL_BINDER_ASYNC, receiver->async_used,
                             receiver->mapped_size / 2, charge, -LINUX_ENOSPC);
            } else {
                for (unsigned i = 0; i < BINDER_ARENA_BLOCKS; ++i) used += binder->payload_used[i] != 0;
                uint64_t block = HOST_BINDER_ARENA_BLOCK;
                record_limit(kernel_current, POOL_BINDER_ARENA, used * block, HOST_BINDER_ARENA_BYTES,
                             (size + block - 1) / block * block, -LINUX_ENOSPC);
            }
        }
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, to, node, data->code,
                    -LINUX_ENOSPC, 0, size, receiver->mapped_size);
        if (reply) fail_pending_reply(binder, pending);
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    }
    tx->buffer_offset = (uint32_t)at;
    // allocate_payload found the blocks of `size` bytes inside the arena.
    assert((uint64_t)tx->payload_block * HOST_BINDER_ARENA_BLOCK + size <= HOST_BINDER_ARENA_BYTES);
    tx->buffer_reserved = 1;
    if (tx->one_way) receiver->async_used += tx->async_charge = (uint32_t)charge;
    unsigned char *payload = transaction_payload(binder, tx);
    if ((data->data_size && guest_copy_in(memory, data->data, payload, (size_t)data->data_size)) ||
        (data->offsets_size && guest_copy_in(memory, data->offsets, payload + padded, (size_t)data->offsets_size))) {
        release_allocation(binder, tx);
        tx->buffer_reserved = 0;
        if (reply) fail_pending_reply(binder, pending);
        return -LINUX_EFAULT;
    }
    memset(payload + data->data_size, 0, (size_t)(padded - data->data_size));
    uint64_t next = padded + data->offsets_size, limit = next + extra;
    memset(payload + next, 0, (size_t)extra);
    uint64_t previous = 0, last_buffer = UINT64_MAX;
    int error = 0;
    for (uint64_t i = 0; !error && i < data->offsets_size / sizeof(uint64_t); ++i) {
        uint64_t offset = parcel_offset(binder, tx, i);
        BinderObject object;
        if (offset < previous || (offset & 3) || offset > data->data_size || data->data_size - offset < sizeof(object)) {
            error = -LINUX_EINVAL;
            break;
        }
        memcpy(&object, payload + offset, sizeof(object));
        if (object.type == BINDER_TYPE_PTR) {
            error = data->data_size - offset < sizeof(BinderBuffer) ? -LINUX_EINVAL
                         : copy_buffer(binder, tx, memory, i, offset, last_buffer, &next, limit);
            last_buffer = i;
            previous = offset + sizeof(BinderBuffer);
        } else if (object.type == BINDER_TYPE_FDA) {
            error = data->data_size - offset < sizeof(BinderFdArray) ? -LINUX_EINVAL
                         : copy_fd_array(file, tx, i, offset, accept_fds, send);
            previous = offset + sizeof(BinderFdArray);
        } else {
            error = translate_object(file, tx, &object, (uint32_t)offset, accept_fds, send);
            memcpy(payload + offset, &object, sizeof(object));
            previous = offset + sizeof(object);
        }
        if (!error) ++tx->translated_objects;
    }
    if (!error && node) {
        tx->target_held = 1;
        change_local_ref(binder, &binder->nodes[node - 1], 1, 1, 0);
    }
    if (!error && send->count) {
        // Its files first, without the lock. Until then the slot is the sender's alone, known by
        // a sequence of its own.
        tx->sequence = ++binder->sequence;
        send->slot = (uint32_t)(tx - binder->transactions) + 1;
        send->token = tx->sequence;
        send->parent = pending ? pending->sequence : 0;
        transaction_state(binder, tx, TX_TAKING);
        return 0;
    }
    return finish_send(file, tx, pending, reply, error, send);
}

// The end of a send, with the lock: the transaction joins its lists and its files become its
// own, or it fails and the sender is told. `error`: what failed before.
static int finish_send(BinderFile *file, KernelBinderTransaction *tx, KernelBinderTransaction *pending, int reply,
                       int error, BinderSend *send) {
    Instance *instance = file->instance;
    KernelBinder *binder = instance->binder;
    int32_t tid = kernel_current->tid;
    uint32_t to = tx->to, node = tx->node;
    KernelBinderProc *receiver = &binder->procs[to - 1];
    // The threads whose lists it joins: the receiving thread's todo, and the sender's count of
    // requests awaiting a reply.
    KernelBinderThread *sender = NULL;
    if (!error && ((tx->to_tid && !thread_of(binder, to, tx->to_tid, 1)) ||
                   (sync_request(tx) && !(sender = thread_of(binder, file->id, tid, 1)))))
        error = -LINUX_ENOSPC;
    if (!error) error = post(binder, file->id, tid, BR_TRANSACTION_COMPLETE, 0, 0);
    if (error) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, to, node, tx->code,
                    error, 0, tx->data_size, tx->offsets_size);
        release_buffer_refs(binder, tx);
        release_allocation(binder, tx);
        tx->buffer_reserved = 0;
        if (tx->state) transaction_state(binder, tx, 0); // the files it would carry stay the sender's (drop_files)
        if (reply) fail_pending_reply(binder, pending);
        return post(binder, file->id, tid, BR_FAILED_REPLY, 0, 0);
    }
    for (unsigned i = 0; i < send->taken; ++i)
        tx->fds[i] = (KernelBinderFd){.right = send->rights[i], .offset = send->wanted[i].offset,
                                      .array = send->wanted[i].array};
    tx->fd_count = (uint8_t)send->taken;
    send->taken = 0;
    tx->sequence = ++binder->sequence;
    tx->parent_sequence = pending ? pending->sequence : 0;
    tx->from_thread = sender ? (uint32_t)(sender - binder->threads) + 1 : 0;
    transaction_state(binder, tx, TX_QUEUED);
    wake_proc(binder, tx->to);
    if (kernel_current->record.log)
        record_ipc(kernel_current, reply ? REC_BINDER_REPLY : REC_BINDER_QUEUE,
                   node ? binder->nodes[node - 1].generation : 0, tx->sequence, tx->parent_sequence,
                   receiver->pid, tx->to_tid, tx->code, 0, reply ? REC_REPLY : tx->one_way ? REC_ONEWAY : 0);
    trace_event(binder, reply ? KERNEL_BINDER_TRACE_REPLY : KERNEL_BINDER_TRACE_QUEUE,
                file->id, to, node, tx->code, 0, tx->sequence, tx->data_size, tx->offsets_size);
    if (reply) finish_request(binder, pending);
    return 0;
}

// What a transaction whose sender is still taking its files loses when its target, or the thread
// it was for, goes: all but the slot, which stays the sender's to end (commit_transaction).
static void orphan_taking(KernelBinder *binder, KernelBinderTransaction *tx) {
    release_buffer_refs(binder, tx);
    release_allocation(binder, tx);
    tx->buffer_reserved = 0;
    tx->to = 0;
    tx->to_tid = 0;
}

// Ends the send of the transaction the caller left TX_TAKING, with the lock taken again:
// `error` is what taking its files came to.
static int commit_transaction(BinderFile *file, int reply, int error, BinderSend *send) {
    KernelBinder *binder = file->instance->binder;
    int32_t tid = kernel_current->tid;
    KernelBinderTransaction *tx = &binder->transactions[send->slot - 1];
    // The sender's endpoint was closed under it, and the slot with it: nobody is left to tell.
    if (tx->state != TX_TAKING || tx->sequence != send->token || tx->from != file->id) return 0;
    KernelBinderTransaction *pending = reply ? pending_reply(binder, file->id, tid) : NULL;
    if (pending && pending->sequence != send->parent) pending = NULL;
    if (!tx->to) {
        // Its target went meanwhile (orphan_taking).
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, tx->node, tx->code, -LINUX_ESRCH, 0, 0, 0);
        transaction_state(binder, tx, 0);
        if (pending) finish_request(binder, pending);
        return post(binder, file->id, tid, BR_DEAD_REPLY, 0, 0);
    }
    if (!error && reply && !pending) error = -LINUX_EINVAL;
    return finish_send(file, tx, pending, reply, error, send);
}

static void free_buffer(BinderFile *file, uint64_t address) {
    KernelBinder *binder = file->instance->binder;
    for (unsigned i = next_transaction(binder, 0); i < KERNEL_BINDER_TRANSACTIONS;
         i = next_transaction(binder, i + 1)) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (!tx->buffer_live || tx->to != file->id || address != file->address + tx->buffer_offset) continue;
        if (tx->flags & TF_CLEAR_BUF) {
            uint64_t size = align_buffer(tx->data_size) + tx->offsets_size;
            memset(file->view + tx->buffer_offset, 0, (size_t)size);
            host_memory_publish(file->backing, tx->buffer_offset, size);
        }
        // A one-way call's end (its state 0, below) lets the next one to the same node run.
        release_buffer_refs(binder, tx);
        trace_event(binder, KERNEL_BINDER_TRACE_FREE, file->id, tx->from, tx->node,
                    tx->code, 0, tx->sequence, address, 0);
        tx->buffer_live = 0;
        tx->buffer_reserved = 0;
        release_allocation(binder, tx);
        if (tx->one_way || tx->state == TX_REPLIED || tx->response_to) transaction_state(binder, tx, 0);
        return;
    }
}

static void thread_exit(Instance *instance, uint32_t proc, int32_t tid) {
    KernelBinder *binder = instance->binder;
    for (unsigned i = next_transaction(binder, 0); i < KERNEL_BINDER_TRANSACTIONS;
         i = next_transaction(binder, i + 1)) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (tx->to != proc || tx->to_tid != tid) continue;
        if (tx->state == TX_TAKING) {
            orphan_taking(binder, tx); // its sender hears of it as it ends the send
            continue;
        }
        if (!tx->response_to && !tx->one_way && tx->state != TX_REPLIED && tx->from)
            post(binder, tx->from, tx->from_tid, BR_DEAD_REPLY, 0, 0);
        // Its files, if it was not delivered, go with its slot (transaction_state).
        if (!tx->buffer_live) {
            release_buffer_refs(binder, tx);
            release_allocation(binder, tx);
            tx->buffer_reserved = 0;
        }
        finish_request(binder, tx);
    }
    KernelBinderThread *thread = thread_of(binder, proc, tid, 0);
    if (!thread) return;
    if (thread->registered && binder->procs[proc - 1].started_threads)
        --binder->procs[proc - 1].started_threads;
    // What is left on its todo are notices and events. The process takes the notices and a
    // pending BR_CLEAR_DEATH_NOTIFICATION_DONE, each in the place its sequence gives it.
    while (thread->todo.head) {
        uint32_t work = thread->todo.head;
        work_remove(binder, work);
        if (BINDER_REF_KIND(work) == WORK_NODE) {
            binder->nodes[BINDER_REF_INDEX(work)].notice_tid = 0;
        } else {
            assert(BINDER_REF_KIND(work) == WORK_EVENT); // its queued transactions ended above
            KernelBinderEvent *event = &binder->events[BINDER_REF_INDEX(work)];
            if (event->command != BR_CLEAR_DEATH_NOTIFICATION_DONE) {
                free_event(binder, event);
                continue;
            }
            event->tid = 0;
        }
        work_insert(binder, proc_list(proc), work);
        wake_proc(binder, proc);
    }
    thread_release(binder, thread);
}

static int command(BinderFile *file, uint32_t code, const void *data) {
    KernelBinder *binder = file->instance->binder;
    int32_t tid = kernel_current->tid;
    uint64_t address;
    switch (code) {
    case BC_FREE_BUFFER:
        memcpy(&address, data, sizeof(address));
        free_buffer(file, address);
        return 0;
    case BC_INCREFS: case BC_ACQUIRE: case BC_RELEASE: case BC_DECREFS: {
        uint32_t id;
        memcpy(&id, data, sizeof(id));
        KernelBinderRef *ref = find_ref(binder, file->id, id);
        if (ref) {
            uint32_t node = ref->node;
            int strong = code == BC_ACQUIRE || code == BC_RELEASE;
            if (code == BC_INCREFS || code == BC_ACQUIRE) increment_ref(binder, ref, strong, 0);
            else decrement_ref(binder, ref, strong);
            trace_event(binder, KERNEL_BINDER_TRACE_REF, file->id, 0, node, code, 0, 0,
                        ref->strong, ref->weak);
        }
        return 0;
    }
    case BC_INCREFS_DONE: case BC_ACQUIRE_DONE: {
        uint64_t identity[2];
        memcpy(identity, data, sizeof(identity));
        KernelBinderNode *node = lookup_node(binder, file->id, identity[0], identity[1]);
        if (node) {
            node->notices &= ~(code == BC_INCREFS_DONE ? NODE_PENDING_WEAK : NODE_PENDING_STRONG);
            trace_event(binder, KERNEL_BINDER_TRACE_NOTICE, file->id, 0,
                        (uint32_t)(node - binder->nodes + 1), code, (int)node->notices,
                        0, identity[0], identity[1]);
            update_node(binder, node, 0);
        }
        return 0;
    }
    case BC_DEAD_BINDER_DONE: {
        uint64_t cookie;
        memcpy(&cookie, data, sizeof(cookie));
        for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) {
            KernelBinderDeath *death = &binder->deaths[i];
            if (death->proc != file->id || death->cookie != cookie || death->state != DEATH_DELIVERED) continue;
            if (death->clear_pending) {
                KernelBinderThread *thread = thread_of(binder, file->id, tid, 0);
                return queue_clear_death(binder, death, thread && thread->looper ? tid : 0);
            }
            if (death->orphan) *death = (KernelBinderDeath){0};
            else death->state = DEATH_ARMED;
            break;
        }
        return 0;
    }
    case BC_REQUEST_DEATH_NOTIFICATION: case BC_CLEAR_DEATH_NOTIFICATION: {
        uint32_t id;
        uint64_t cookie;
        memcpy(&id, data, sizeof(id));
        memcpy(&cookie, (const unsigned char *)data + sizeof(id), sizeof(cookie));
        KernelBinderRef *ref = find_ref(binder, file->id, id);
        if (!ref) return 0;
        if (code == BC_CLEAR_DEATH_NOTIFICATION) {
            if (!ref->death) return 0;
            KernelBinderDeath *death = &binder->deaths[ref->death - 1];
            if (death->cookie != cookie) return 0;
            if (death->state == DEATH_QUEUED || death->state == DEATH_DELIVERED) {
                death->clear_pending = 1;
                ref->death = 0;
                return 0;
            }
            KernelBinderThread *thread = thread_of(binder, file->id, tid, 0);
            int error = queue_clear_death(binder, death, thread && thread->looper ? tid : 0);
            if (!error) ref->death = 0;
            return error;
        } else if (!ref->death) {
            KernelBinderDeath *death = new_death(binder);
            if (!death) return -LINUX_ENOSPC;
            *death = (KernelBinderDeath){.proc = file->id, .node = id, .cookie = cookie, .state = DEATH_ARMED};
            ref->death = (uint32_t)(death - binder->deaths + 1);
            if (!binder->nodes[id - 1].owner) {
                int error = queue_death(binder, death);
                if (error) {
                    ref->death = 0;
                    *death = (KernelBinderDeath){0};
                }
                return error;
            }
        }
        return 0;
    }
    case BC_REGISTER_LOOPER: case BC_ENTER_LOOPER: case BC_EXIT_LOOPER: {
        KernelBinderThread *thread = thread_of(binder, file->id, tid, 1);
        if (!thread) return -LINUX_ENOSPC;
        assert(file->id && file->id <= KERNEL_BINDER_PROCS); // an open binder's slot (binder_open)
        KernelBinderProc *proc = &binder->procs[file->id - 1];
        if (code == BC_REGISTER_LOOPER && !thread->looper && proc->requested_threads) {
            --proc->requested_threads;
            ++proc->started_threads;
            thread->registered = 1;
        }
        thread->looper = code != BC_EXIT_LOOPER;
        if (code == BC_EXIT_LOOPER) set_waiting(binder, thread, 0);
        return 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

// BC_TRANSACTION, BC_REPLY and their _SG forms: one hold of the lock, or, for a transaction that
// carries descriptors, two with the taking of their files between them ("Files in flight").
static int transact(BinderFile *file, const GuestMemory *memory, uint32_t code, const void *data,
                    const BinderWriteRead *io) {
    BinderTransaction tx;
    uint64_t extra = 0;
    memcpy(&tx, data, sizeof(tx));
    if (word_size(code) > sizeof(tx)) memcpy(&extra, (const unsigned char *)data + sizeof(tx), sizeof(extra));
    int reply = code == BC_REPLY || code == BC_REPLY_SG;
    Instance *instance = file->instance;
    BinderSend send;
    send.slot = 0;
    send.count = send.taken = 0;
    lock(instance);
    int error = queue_transaction(file, memory, &tx, reply, extra, &send);
    if (send.slot) {
        unlock(instance);
        int taken = take_files(file, &send);
        lock(instance);
        error = commit_transaction(file, reply, taken, &send);
    }
    if (error) trace_event(instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                           code, error, 0, io->write_consumed, io->write_size);
    unlock(instance);
    drop_files(file, &send);
    return error;
}

static int write_commands(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    unsigned char payload[72];
    while (io->write_consumed < io->write_size) {
        uint32_t code = 0;
        uint64_t available = io->write_size - io->write_consumed;
        uint64_t address = io->write_buffer + io->write_consumed;
        if (available < sizeof(code)) goto invalid_command;
        if (guest_copy_in(memory, address, &code, sizeof(code))) goto bad_command_address;
        uint32_t size = word_size(code);
        if (size > sizeof(payload) || available - sizeof(code) < size) goto invalid_command;
        if (size && guest_copy_in(memory, address + sizeof(code), payload, size)) goto bad_command_address;
        int error;
        if (code == BC_TRANSACTION || code == BC_REPLY || code == BC_TRANSACTION_SG || code == BC_REPLY_SG) {
            error = transact(file, memory, code, payload, io);
        } else {
            lock(file->instance);
            error = command(file, code, payload);
            if (error) trace_event(file->instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                                   code, error, 0, io->write_consumed, io->write_size);
            unlock(file->instance);
        }
        if (error) return error;
        io->write_consumed += sizeof(code) + size;
        continue;
invalid_command:
        lock(file->instance);
        trace_event(file->instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                    code, -LINUX_EINVAL, 0, io->write_consumed, io->write_size);
        unlock(file->instance);
        return -LINUX_EINVAL;
bad_command_address:
        lock(file->instance);
        trace_event(file->instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                    code, -LINUX_EFAULT, 0, io->write_consumed, io->write_size);
        unlock(file->instance);
        return -LINUX_EFAULT;
    }
    return 0;
}

static uint64_t buffer_size(const KernelBinderTransaction *tx) {
    uint64_t length = align_buffer(tx->data_size) + tx->offsets_size + tx->extra_size;
    return length ? length : 8;
}

static uint64_t buffer_offset(KernelBinder *binder, uint32_t proc, uint64_t size, uint64_t length) {
    uint64_t hint = binder->procs[proc - 1].buffer_hint;
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint64_t at = pass ? 0 : hint;
        uint64_t limit = size; // the wraparound search can cross the hint
        while (at <= limit && length <= limit - at) {
            uint64_t next = at;
            for (unsigned i = next_transaction(binder, 0); i < KERNEL_BINDER_TRANSACTIONS;
                 i = next_transaction(binder, i + 1)) {
                const KernelBinderTransaction *tx = &binder->transactions[i];
                if (!tx->buffer_reserved || tx->to != proc) continue;
                uint64_t end = tx->buffer_offset + buffer_size(tx);
                if (tx->buffer_offset < at + length && end > next) next = end;
            }
            if (at == next) {
                binder->procs[proc - 1].buffer_hint = at + length == size ? 0 : (uint32_t)(at + length);
                return at;
            }
            at = next;
        }
    }
    return UINT64_MAX;
}

// The files of a transaction being received, between its leaving its list (TX_INSTALLING) and
// its delivery: the receiver's copy of them and the descriptors it made, on its stack.
typedef struct {
    uint32_t slot;    // the transaction's, plus one
    uint64_t token;   // its sequence
    int32_t to_tid;   // the thread it was queued for, which it goes back to if it is not delivered
    unsigned count, installed;
    int error;        // what installing came to
    int release;      // delivered: the files are this thread's to let go of
    KernelBinderFd files[KERNEL_BINDER_FDS];
    int descriptors[KERNEL_BINDER_FDS];
} BinderInstall;

// Takes the transaction off its list for the calling thread, which installs its files without
// the lock and then delivers it (deliver). The transaction keeps the files.
static void begin_install(BinderFile *file, KernelBinderTransaction *tx, BinderInstall *install) {
    KernelBinder *binder = file->instance->binder;
    install->slot = (uint32_t)(tx - binder->transactions) + 1;
    install->token = tx->sequence;
    install->to_tid = tx->to_tid;
    install->count = tx->fd_count;
    install->installed = 0;
    install->error = 0;
    memcpy(install->files, tx->fds, tx->fd_count * sizeof(tx->fds[0]));
    transaction_state(binder, tx, TX_INSTALLING);
    tx->to_tid = kernel_current->tid; // its end, if this thread's comes first (thread_exit)
}

// Without the lock: a descriptor of the calling process for each file, as far as they install.
static void install_files(BinderFile *file, BinderInstall *install) {
    GuestSockets sockets;
    const KernelFilePlace place = file_place(file->instance, &sockets);
    while (install->installed < install->count) {
        int hold_taken;
        int fd = kernel_file_right_install(&place, &install->files[install->installed].right, GUEST_FD_CLOEXEC, 0,
                                           &hold_taken);
        if (fd < 0) {
            install->error = fd;
            return;
        }
        install->descriptors[install->installed++] = fd;
    }
}

static void close_installed(BinderInstall *install) {
    GuestFdTable *table = kernel_task_files(kernel_current)->table;
    while (install->installed) guest_fd_close(table, install->descriptors[--install->installed]);
}

// The transaction the install began with, if it is still that one: its receiver's endpoint, or
// the receiving thread, may have ended meanwhile, and its slot with it.
static KernelBinderTransaction *installing(BinderFile *file, const BinderInstall *install) {
    assert(install->slot && install->slot <= KERNEL_BINDER_TRANSACTIONS); // begin_install's
    KernelBinderTransaction *tx = &file->instance->binder->transactions[install->slot - 1];
    return tx->state == TX_INSTALLING && tx->sequence == install->token && tx->to == file->id ? tx : NULL;
}

static int32_t sender_pid(const BinderFile *file, const KernelBinderTransaction *tx) {
    if (!tx->from || tx->one_way || tx->response_to) return 0;
    Instance *instance = file->instance;
    return kernel_ptable_pid_visible(instance->processes, file->pid, instance->binder->procs[tx->from - 1].pid);
}

static void fixup_buffers(KernelBinder *binder, const KernelBinderTransaction *tx, unsigned char *view, uint64_t base) {
    for (uint64_t i = 0; i < tx->offsets_size / sizeof(uint64_t); ++i) {
        BinderBuffer buffer;
        if (buffer_at(binder, tx, i, &buffer)) continue;
        uint64_t address = base + buffer.buffer;
        uint64_t offset = parcel_offset(binder, tx, i) + offsetof(BinderBuffer, buffer);
        memcpy(view + offset, &address, sizeof(address));
        if (buffer.flags & BINDER_BUFFER_HAS_PARENT) {
            BinderBuffer parent;
            if (!buffer_at(binder, tx, buffer.parent, &parent))
                memcpy(view + parent.buffer + buffer.parent_offset, &address, sizeof(address));
        }
    }
}

// Whether the receiver's mapping has the room the transaction reserved in it.
static int deliverable(const BinderFile *file, const KernelBinderTransaction *tx) {
    uint64_t length = buffer_size(tx), at = tx->buffer_offset;
    return file->view && tx->buffer_reserved && at <= file->size && length <= file->size - at;
}

// The transaction is not delivered now (the reader's memory would not take it): it goes back to
// the list it came from, for the next read.
static void requeue(KernelBinder *binder, KernelBinderTransaction *tx, const BinderInstall *install) {
    tx->to_tid = install->to_tid;
    transaction_state(binder, tx, TX_QUEUED);
    wake_proc(binder, tx->to);
}

// Delivers the transaction to the calling thread. `install`: the descriptors made of its files
// (begin_install, install_files), for one that carries any; NULL for one that carries none.
static int deliver(BinderFile *file, const GuestMemory *memory, uint64_t address, KernelBinderTransaction *tx,
                   BinderInstall *install) {
    KernelBinder *binder = file->instance->binder;
    uint32_t code = tx->response_to ? BR_REPLY : BR_TRANSACTION;
    unsigned char output[sizeof(code) + sizeof(BinderTransaction)];
    int32_t tid = kernel_current->tid;
    uint64_t length = buffer_size(tx), at = tx->buffer_offset;
    if (!deliverable(file, tx)) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, tx->from, tx->node,
                    tx->code, -LINUX_ENOSPC, tx->sequence, length, file->size);
        if (install) close_installed(install);
        if (!tx->one_way && !tx->response_to && tx->from)
            post(binder, tx->from, tx->from_tid, BR_FAILED_REPLY, 0, 0);
        release_buffer_refs(binder, tx);
        release_allocation(binder, tx);
        tx->buffer_reserved = 0;
        transaction_state(binder, tx, 0); // its files with it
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
    assert(install || !tx->fd_count); // files are installed first, without the lock (read_one)
    int error = install ? install->error : 0;
    if (!error && guest_memory_prefix(memory, (GuestAddress){address}, sizeof(output), GUEST_WRITE) != sizeof(output))
        error = -LINUX_EFAULT;
    if (!error) {
        unsigned char *view = file->view + at;
        if (tx->data_size || tx->offsets_size) memcpy(view, transaction_payload(binder, tx), (size_t)length);
        else memset(view, 0, (size_t)length);
        fixup_buffers(binder, tx, view, data.data);
        for (unsigned i = 0; install && i < install->installed; ++i) {
            const KernelBinderFd *right = &install->files[i];
            if (right->array) {
                int32_t value = install->descriptors[i];
                memcpy(view + right->offset, &value, sizeof(value));
            } else {
                uint64_t value = (uint32_t)install->descriptors[i];
                memcpy(view + right->offset + offsetof(BinderObject, value), &value, sizeof(value));
            }
        }
        host_memory_publish(file->backing, at, length);
        error = guest_copy_out(memory, address, output, sizeof(output));
    }
    if (error) {
        trace_event(binder, KERNEL_BINDER_TRACE_FAIL, file->id, tx->from, tx->node,
                    tx->code, error, tx->sequence, 0, 0);
        if (install) close_installed(install);
        if (error == -LINUX_EFAULT) {
            if (install) requeue(binder, tx, install);
            return error;
        }
        if (!tx->one_way && !tx->response_to && tx->from)
            post(binder, tx->from, tx->from_tid, BR_FAILED_REPLY, 0, 0);
        release_buffer_refs(binder, tx);
        release_allocation(binder, tx);
        tx->buffer_reserved = 0;
        transaction_state(binder, tx, 0); // its files with it
        code = BR_FAILED_REPLY;
        return guest_copy_out(memory, address, &code, sizeof(code)) ? -LINUX_EFAULT : (int)sizeof(code);
    }
    // Its files are the receiver's descriptors now: what the transaction held of them is the
    // caller's to let go of, once the lock is.
    if (install) install->release = 1;
    tx->fd_count = 0;
    tx->buffer_live = 1;
    tx->to_tid = tid;
    transaction_state(binder, tx, TX_DELIVERED);
    if (kernel_current->record.log)
        record_ipc(kernel_current, REC_BINDER_DELIVER, tx->node ? binder->nodes[tx->node - 1].generation : 0,
                   tx->sequence, tx->parent_sequence, tx->from ? binder->procs[tx->from - 1].pid : 0,
                   tx->from_tid, tx->code, (int)code, tx->response_to ? REC_REPLY : tx->one_way ? REC_ONEWAY : 0);
    trace_event(binder, KERNEL_BINDER_TRACE_DELIVER, file->id, tx->from, tx->node,
                tx->code, (int)code, tx->sequence, data.data, data.offsets);
    return (int)sizeof(output);
}

// Whether the thread waits for a reply to a synchronous request of its own.
static int awaiting_reply(KernelBinder *binder, uint32_t proc, int32_t tid) {
    const KernelBinderThread *thread = thread_of(binder, proc, tid, 0);
    return thread && thread->outgoing;
}

// The next work for the calling thread, as binder_thread_read takes it: the head of the thread's
// todo, else, when the thread may take process work, the head of the process's. Each list is in
// the order its work was queued, so the head is the oldest.
static uint32_t ready_work(BinderFile *file, int *allow_proc) {
    KernelBinder *binder = file->instance->binder;
    KernelBinderThread *thread = thread_of(binder, file->id, kernel_current->tid, 0);
    // Linux drains the calling thread's todo list before the process todo list. A waiting caller
    // (its transaction stack or a request of its own in flight) does not take process work.
    if (thread && thread->todo.head) {
        // As in binder_thread_read, draining thread work must not make this read eligible for
        // process work. libbinder may still hold caller locks while waiting for a one-way completion.
        *allow_proc = 0;
        return thread->todo.head;
    }
    *allow_proc = *allow_proc && thread && thread->looper && !thread->incoming.head && !thread->outgoing;
    return *allow_proc ? binder->procs[file->id - 1].todo.head : 0;
}

static int read_node(BinderFile *file, const GuestMemory *memory, uint64_t address, uint64_t capacity,
                     KernelBinderNode *node) {
    unsigned interest = node_interest(node), old = node->notices, next = old;
    uint32_t commands[2];
    unsigned count = 0;
    if ((interest & NODE_HAS_WEAK) && !(old & NODE_HAS_WEAK)) {
        commands[count++] = BR_INCREFS;
        next |= NODE_HAS_WEAK | NODE_PENDING_WEAK;
    }
    if ((interest & NODE_HAS_STRONG) && !(old & NODE_HAS_STRONG)) {
        commands[count++] = BR_ACQUIRE;
        next |= NODE_HAS_STRONG | NODE_PENDING_STRONG;
    }
    if (!(interest & NODE_HAS_STRONG) && (old & NODE_HAS_STRONG)) {
        commands[count++] = BR_RELEASE;
        next &= ~NODE_HAS_STRONG;
    }
    if (!(interest & NODE_HAS_WEAK) && (old & NODE_HAS_WEAK)) {
        commands[count++] = BR_DECREFS;
        next &= ~NODE_HAS_WEAK;
    }
    enum { NOTICE_BYTES = sizeof(uint32_t) + 2 * sizeof(uint64_t) };
    unsigned char output[2 * NOTICE_BYTES];
    unsigned size = count * NOTICE_BYTES;
    if (!count) return -LINUX_EAGAIN;
    if (capacity < size) return -LINUX_ENOSPC;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char *message = output + i * NOTICE_BYTES;
        memcpy(message, &commands[i], sizeof(commands[i]));
        memcpy(message + sizeof(commands[i]), &node->pointer, sizeof(node->pointer));
        memcpy(message + sizeof(commands[i]) + sizeof(node->pointer), &node->cookie, sizeof(node->cookie));
    }
    if (guest_copy_out(memory, address, output, size)) return -LINUX_EFAULT;
    if (kernel_current->record.log)
        for (unsigned i = 0; i < count; ++i)
            record_ipc(kernel_current, REC_BINDER_NOTICE, node->generation, node->notice_sequence,
                       0, 0, 0, commands[i], (int)next, 0);
    trace_event(file->instance->binder, KERNEL_BINDER_TRACE_NOTICE, file->id, 0,
                (uint32_t)(node - file->instance->binder->nodes + 1), commands[0],
                (int)next, node->notice_sequence, node->pointer, node->cookie);
    node->notices = next;
    update_node(file->instance->binder, node, 0);
    return (int)size;
}

// read_one's answer for a transaction that carries files: it left its list (begin_install), and
// the caller installs them without the lock and delivers it (read_available). No errno.
enum { READ_INSTALL = -(1 << 20) };

static int read_one(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io,
                    int *transaction, int *allow_proc, BinderInstall *install) {
    KernelBinder *binder = file->instance->binder;
    uint32_t work = ready_work(file, allow_proc);
    uint64_t address = io->read_buffer + io->read_consumed;
    uint64_t available = io->read_size - io->read_consumed;
    if (!work) return -LINUX_EAGAIN;
    unsigned index = BINDER_REF_INDEX(work);
    if (BINDER_REF_KIND(work) == WORK_NODE) return read_node(file, memory, address, available, &binder->nodes[index]);
    if (BINDER_REF_KIND(work) == WORK_EVENT) {
        KernelBinderEvent *event = &binder->events[index];
        unsigned char output[sizeof(uint32_t) + 2 * sizeof(uint64_t)];
        size_t size = sizeof(event->command) + word_size(event->command);
        if (available < size) return -LINUX_ENOSPC;
        memcpy(output, &event->command, sizeof(event->command));
        memcpy(output + sizeof(event->command), &event->pointer, sizeof(event->pointer));
        memcpy(output + sizeof(event->command) + sizeof(event->pointer), &event->cookie, sizeof(event->cookie));
        if (guest_copy_out(memory, address, output, size)) return -LINUX_EFAULT;
        trace_event(file->instance->binder,
                    event->command == BR_DEAD_REPLY || event->command == BR_FAILED_REPLY
                        ? KERNEL_BINDER_TRACE_FAIL : KERNEL_BINDER_TRACE_DELIVER,
                    file->id, 0, 0, event->command, 0, event->sequence,
                    event->pointer, event->cookie);
        if (event->command == BR_DEAD_BINDER || event->command == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
            uint32_t id = (uint32_t)event->cookie;
            if (id && id <= KERNEL_BINDER_REFS) {
                KernelBinderDeath *death = &file->instance->binder->deaths[id - 1];
                if (event->command == BR_DEAD_BINDER) death->state = DEATH_DELIVERED;
                else *death = (KernelBinderDeath){0};
            }
            if (event->command == BR_DEAD_BINDER) *transaction = 1;
        }
        free_event(binder, event);
        return (int)size;
    }
    KernelBinderTransaction *tx = &binder->transactions[index];
    if (available < sizeof(uint32_t) + sizeof(BinderTransaction)) return -LINUX_ENOSPC;
    // One that cannot be delivered fails as it is, its files never installed.
    if (tx->fd_count && deliverable(file, tx)) {
        begin_install(file, tx, install);
        return READ_INSTALL;
    }
    int result = deliver(file, memory, address, tx, NULL);
    if (result > 0) *transaction = 1;
    return result;
}

static int read_available(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io, int armed) {
    // Each read starts with BR_NOOP and stops after at most one transaction.
    if (!io->read_consumed) {
        uint32_t noop = BR_NOOP;
        if (io->read_size < sizeof(noop)) return -LINUX_ENOSPC;
        if (guest_copy_out(memory, io->read_buffer, &noop, sizeof(noop))) return -LINUX_EFAULT;
        io->read_consumed = sizeof(noop);
    }
    int nonblock = (file->flags & KOPEN_NONBLOCK) != 0;
    int delivered = 0, result = 0, allow_proc = 1;
    lock(file->instance);
    KernelBinder *binder = file->instance->binder;
    KernelBinderThread *thread = thread_of(binder, file->id, kernel_current->tid, 1);
    if (!thread) {
        unlock(file->instance);
        return -LINUX_ENOSPC;
    }
    set_waiting(binder, thread, 0);
    thread->parked = 0;
    BinderInstall install = {0}; // begin_install fills it, for a transaction with files
    while (io->read_size - io->read_consumed >= sizeof(uint32_t)) {
        int transaction = 0;
        result = read_one(file, memory, io, &transaction, &allow_proc, &install);
        if (result == READ_INSTALL) {
            // Its files become descriptors without the lock ("Files in flight").
            unlock(file->instance);
            install_files(file, &install);
            lock(file->instance);
            KernelBinderTransaction *tx = installing(file, &install);
            thread = thread_of(binder, file->id, kernel_current->tid, 1);
            if (!tx || !thread) {
                // The endpoint was closed meanwhile (or no thread record is left): the
                // transaction ended, or ends with it.
                close_installed(&install);
                result = thread ? -LINUX_EAGAIN : -LINUX_ENOSPC;
                if (!thread) break;
                continue;
            }
            result = deliver(file, memory, io->read_buffer + io->read_consumed, tx, &install);
            if (result > 0) transaction = 1;
        }
        if (result <= 0) break;
        io->read_consumed += (uint64_t)result;
        delivered = 1;
        if (transaction) break;
    }
    if (delivered && thread) thread->traced_wait = 0;
    if (delivered && thread && thread->looper) {
        KernelBinderProc *proc = &binder->procs[file->id - 1];
        // Another of its threads waits (this one stopped waiting above).
        int another_waiting = proc->waiting_threads != 0;
        if (!proc->requested_threads && !another_waiting && proc->started_threads < proc->max_threads) {
            uint32_t spawn = BR_SPAWN_LOOPER;
            if (guest_copy_out(memory, io->read_buffer, &spawn, sizeof(spawn))) result = -LINUX_EFAULT;
            else ++proc->requested_threads;
        }
    }
    if (!delivered && result == -LINUX_EAGAIN && !nonblock && thread->need_return) result = 0;
    if (!delivered && result == -LINUX_EAGAIN && !nonblock) {
        if (kernel_current->record.log) {
            const KernelBinderTransaction *request = NULL;
            for (unsigned i = next_transaction(binder, 0); i < KERNEL_BINDER_TRANSACTIONS;
                 i = next_transaction(binder, i + 1)) {
                const KernelBinderTransaction *candidate = &binder->transactions[i];
                if (!candidate->one_way && !candidate->response_to && candidate->from == file->id &&
                    candidate->from_tid == kernel_current->tid &&
                    (candidate->state == TX_QUEUED || candidate->state == TX_DELIVERED) &&
                    (!request || request->sequence < candidate->sequence)) request = candidate;
            }
            record_ipc(kernel_current, REC_BINDER_WAIT, file->id, request ? request->sequence : 0,
                       request ? request->parent_sequence : 0,
                       request && request->to ? binder->procs[request->to - 1].pid : 0,
                       request && request->state == TX_DELIVERED ? request->to_tid : 0,
                       request ? request->code : 0, 0, 0);
        }
        if (!thread->traced_wait)
            trace_event(binder, KERNEL_BINDER_TRACE_WAIT, file->id, 0, 0, 0, 0, 0, 0, 0);
        thread->traced_wait = 1;
        set_waiting(binder, thread, 1);
        thread->parked = armed;
    } else if (thread) {
        thread->need_return = 0;
    }
    unlock(file->instance);
    if (install.release)
        for (unsigned i = 0; i < install.count; ++i) kernel_file_right_release(file->instance, &install.files[i].right);
    if (result == -LINUX_EFAULT) return result;
    if (delivered) return 0;
    if (!result) return 0;
    if (result == -LINUX_EAGAIN && !nonblock) return 1;
    return result;
}

// ioctl can park while another worker is servicing a request. Its byte cursors
// are already visible when this happens, so a retry resumes after the writes.
static int64_t read_commands(BinderFile *file, const GuestMemory *memory, BinderWriteRead *io) {
    int result = read_available(file, memory, io, 0);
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
            result = read_available(file, memory, io, 1);
            if (result == 1) {
                int64_t hold = kernel_park_hold(task, 1, 0, NULL, -1);
                if (hold == KERNEL_PARK) return hold;
                lock(file->instance);
                KernelBinderThread *thread = thread_of(file->instance->binder, file->id, task->tid, 0);
                if (thread) {
                    set_waiting(file->instance->binder, thread, 0);
                    thread->parked = 0;
                }
                unlock(file->instance);
                return hold;
            }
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
        result = read_available(file, memory, io, 1);
        if (result != 1) break;
        kernel_block_begin(task);
        int error = kernel_blocker_wait_interruptible(&blocker, -1);
        kernel_block_end(task);
        if (error) result = error;
    }
    kernel_wq_remove(&file->watch.queue, &waiter);
    kernel_blocker_destroy(&blocker);
    lock(file->instance);
    KernelBinderThread *thread = thread_of(file->instance->binder, file->id, task->tid, 0);
    if (thread) {
        set_waiting(file->instance->binder, thread, 0);
        thread->parked = 0;
    }
    unlock(file->instance);
    return result;
}

static int64_t write_read(BinderFile *file, const GuestMemory *memory, uint64_t argument) {
    BinderWriteRead io;
    if (guest_copy_in(memory, argument, &io, sizeof(io))) return -LINUX_EFAULT;
    if (io.write_consumed > io.write_size || io.read_consumed > io.read_size ||
        (io.write_size && !guest_user_range((GuestAddress){io.write_buffer}, io.write_size)) ||
        (io.read_size && !guest_user_range((GuestAddress){io.read_buffer}, io.read_size))) {
        lock(file->instance);
        trace_event(file->instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                    BINDER_WRITE_READ, -LINUX_EINVAL, 0, io.write_consumed, io.write_size);
        unlock(file->instance);
        return -LINUX_EINVAL;
    }
    if (guest_memory_prefix(memory, (GuestAddress){argument}, sizeof(io), GUEST_WRITE) != sizeof(io))
        return -LINUX_EFAULT;
    int64_t result = write_commands(file, memory, &io);
    uint64_t read_consumed = io.read_consumed;
    if (!result && io.read_consumed < io.read_size) result = read_commands(file, memory, &io);
    // Linux only advances read_consumed when binder_thread_read succeeds. BR_NOOP may
    // already be in the buffer when a blocking read is interrupted or parked.
    if (result < 0) io.read_consumed = read_consumed;
    if (result < 0 && result != KERNEL_PARK) {
        lock(file->instance);
        trace_event(file->instance->binder, KERNEL_BINDER_TRACE_FAIL, file->id, 0, 0,
                    BINDER_WRITE_READ, (int)result, 0, io.read_consumed, io.read_size);
        unlock(file->instance);
    }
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
    case BINDER_SET_MAX_THREADS:
        if (guest_copy_in(memory, argument, &value, sizeof(value))) return -LINUX_EFAULT;
        lock(instance);
        binder->procs[file->id - 1].max_threads = value;
        unlock(instance);
        return 0;
    case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
        return guest_copy_in(memory, argument, &value, sizeof(value));
    case BINDER_THREAD_EXIT:
        lock(instance);
        thread_exit(instance, file->id, kernel_current->tid);
        unlock(instance);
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
            MmSource source = {.host_file = handle, .length = size, .shared_no_write = 1, .memory_object = 1,
                               .forbidden_access = GUEST_WRITE, .mapping_flags = GUEST_DONTFORK};
            int64_t address = map(context, shared, &source);
            if (address >= 0) {
                file->address = (uint64_t)address;
                file->size = size;
                file->backing = handle;
                file->view = view;
                instance->binder->procs[file->id - 1].flags |= PROC_MAPPED;
                instance->binder->procs[file->id - 1].mapped_size = (uint32_t)size;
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
    trace_event(binder, KERNEL_BINDER_TRACE_CLOSE, id, 0, 0, 0, 0, 0, 0, 0);
    unsigned domain = proc->domain;
    if (binder->managers[domain] == id) binder->managers[domain] = 0;
    for (unsigned i = 0; i < binder->events_used; ++i)
        if (binder->events[i].proc == id) free_event(binder, &binder->events[i]);
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i)
        if (binder->deaths[i].proc == id) binder->deaths[i] = (KernelBinderDeath){0};
    for (unsigned i = 0; i < KERNEL_BINDER_TRANSACTIONS; ++i) {
        KernelBinderTransaction *tx = &binder->transactions[i];
        if (!tx->state) continue;
        if (tx->state == TX_RETIRED) continue; // nobody's: only its files are left
        if (tx->state == TX_TAKING && tx->from != id) {
            // Its sender is taking its files and ends the send itself: with BR_DEAD_REPLY.
            if (tx->to == id) orphan_taking(binder, tx);
            continue;
        }
        // Its files, where it holds any, go with its slot (transaction_state).
        if (tx->to == id) {
            if (tx->from && tx->from != id && !tx->response_to && !tx->one_way && tx->state != TX_REPLIED)
                post(binder, tx->from, tx->from_tid, BR_DEAD_REPLY, 0, 0);
            release_buffer_refs(binder, tx);
            release_allocation(binder, tx);
            tx->buffer_reserved = 0;
            transaction_state(binder, tx, 0);
            tx->buffer_live = 0;
        } else if (tx->from == id) {
            if ((!tx->one_way && !tx->response_to && tx->state == TX_QUEUED) || tx->state == TX_TAKING) {
                if (tx->to) {
                    release_buffer_refs(binder, tx);
                    release_allocation(binder, tx);
                }
                tx->buffer_reserved = 0;
                transaction_state(binder, tx, 0);
            }
            tx->from = 0;
        }
    }
    for (unsigned i = 0; i < KERNEL_BINDER_REFS; ++i) {
        KernelBinderRef *ref = &binder->refs[i];
        if (!ref->proc) continue;
        KernelBinderNode *node = &binder->nodes[ref->node - 1];
        if (ref->proc == id) {
            remove_ref(binder, ref);
        } else if (node->owner == id && ref->death) {
            queue_death(binder, &binder->deaths[ref->death - 1]);
        }
    }
    for (unsigned i = 0; i < binder->nodes_used; ++i) {
        KernelBinderNode *node = &binder->nodes[i];
        if (node->owner != id) continue;
        notice_dequeue(binder, node);
        node->owner = 0;
        node->notices = 0;
        update_node(binder, node, 0);
    }
    // Its threads' lists are empty now: their transactions ended, events and notices went above.
    for (unsigned i = 0; i < binder->threads_used; ++i)
        if (binder->threads[i].proc == id) thread_release(binder, &binder->threads[i]);
    assert(!proc->todo.head && !proc->async.head);
    *proc = (KernelBinderProc){0};
    atomic_fetch_sub(&binder->active, 1);
}

void kernel_binder_process_gone(Instance *instance, int32_t pid) {
    if (!instance || !instance->binder || pid <= 0 || !atomic_load(&instance->binder->active)) return;
    lock(instance);
    for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i)
        if (instance->binder->procs[i].pid == pid) close_endpoint(instance, i + 1);
    unlock(instance);
}

void kernel_binder_thread_gone(Instance *instance, int32_t pid, int32_t tid) {
    if (!instance || !instance->binder || pid <= 0 || !atomic_load(&instance->binder->active)) return;
    lock(instance);
    for (unsigned i = 0; i < KERNEL_BINDER_PROCS; ++i)
        if (instance->binder->procs[i].pid == pid) thread_exit(instance, i + 1, tid);
    unlock(instance);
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
    lock(file->instance);
    int allow_proc = 1;
    uint32_t work = ready_work(file, &allow_proc);
    unlock(file->instance);
    return work ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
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

// Linux's binder_flush: each close of a descriptor sends the process's threads back from their reads,
// with nothing read. libbinder ends its threads so: a thread that reads on finds the descriptor gone
// (IPCThreadState::stopProcess, which app_process calls before it waits for its threads).
static void binder_flush(void *object) {
    BinderFile *file = object;
    if (!owned(file) || !file->id) return;
    lock(file->instance);
    KernelBinder *binder = file->instance->binder;
    for (unsigned i = 0; i < binder->threads_used; ++i)
        if (binder->threads[i].proc == file->id) binder->threads[i].need_return = 1;
    wake_proc(binder, file->id);
    unlock(file->instance);
}

static void binder_close(void *object) {
    BinderFile *file = object;
    if (file->watch.point) kernel_wake_unwatch(file->instance->wake, &file->watch);
    if (file->id) {
        lock(file->instance);
        if (file->instance->binder->procs[file->id - 1].pid == file->pid) close_endpoint(file->instance, file->id);
        unlock(file->instance);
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
    .flush = binder_flush,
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
            if (linux_trace_mask() & TRACE_CAT_BINDER) instance->binder->trace_enabled = 1;
            trace_event(instance->binder, KERNEL_BINDER_TRACE_OPEN, file->id, 0, 0, 0, 0, 0, 0, 0);
            atomic_fetch_add(&instance->binder->active, 1);
            break;
        }
        unlock(instance);
        if (!file->id) {
            free(file);
            return -LINUX_ENFILE;
        }
        kernel_wake_watch(instance->wake, &file->watch, &instance->binder->changed[file->id - 1]);
    }
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .metadata = file, .ops = &binder_ops}};
    return 0;
}
