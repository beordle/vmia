#ifndef VMIA_CORE_BINDER_STATE_H
#define VMIA_CORE_BINDER_STATE_H

#include "core/event/wake.h"
#include "core/instance/object.h"
#include "core/net/file_right.h"

struct Instance;

#ifndef HOST_BINDER_PAYLOAD
#define HOST_BINDER_PROCS 256
#define HOST_BINDER_NODES 4096
#define HOST_BINDER_REFS 4096
#define HOST_BINDER_EVENTS 2048
#define HOST_BINDER_TRANSACTIONS 4096
#define HOST_BINDER_PAYLOAD (256 * 1024)
#define HOST_BINDER_FDS 64
#define HOST_BINDER_THREADS 1024
#endif
#define HOST_BINDER_ARENA_BLOCK 4096
#define HOST_BINDER_ARENA_BYTES (HOST_BINDER_PAYLOAD * (HOST_BINDER_TRANSACTIONS < 256 ? HOST_BINDER_TRANSACTIONS : 256))
#ifndef HOST_BINDER_TRACE_EVENTS
#define HOST_BINDER_TRACE_EVENTS 8192
#endif

enum {
    KERNEL_BINDER_DOMAINS = 3,
    KERNEL_BINDER_FIRST_INO = 121,
    KERNEL_BINDER_PROCS = HOST_BINDER_PROCS,
    KERNEL_BINDER_NODES = HOST_BINDER_NODES,
    KERNEL_BINDER_REFS = HOST_BINDER_REFS,
    KERNEL_BINDER_EVENTS = HOST_BINDER_EVENTS,
    KERNEL_BINDER_TRANSACTIONS = HOST_BINDER_TRANSACTIONS,
    KERNEL_BINDER_PAYLOAD = HOST_BINDER_PAYLOAD,
    KERNEL_BINDER_FDS = HOST_BINDER_FDS,
    KERNEL_BINDER_THREADS = HOST_BINDER_THREADS,
    KERNEL_BINDER_TRACE_EVENTS = HOST_BINDER_TRACE_EVENTS,
};

enum {
    KERNEL_BINDER_TRACE_OPEN = 1, KERNEL_BINDER_TRACE_CLOSE,
    KERNEL_BINDER_TRACE_QUEUE, KERNEL_BINDER_TRACE_DELIVER,
    KERNEL_BINDER_TRACE_REPLY, KERNEL_BINDER_TRACE_FREE,
    KERNEL_BINDER_TRACE_NOTICE, KERNEL_BINDER_TRACE_REF,
    KERNEL_BINDER_TRACE_DEATH, KERNEL_BINDER_TRACE_WAIT,
    KERNEL_BINDER_TRACE_FAIL,
};

typedef struct {
    uint64_t sequence, time_ns, transaction, pointer, cookie;
    int32_t pid, tid, peer_pid, result;
    uint32_t kind, domain, proc, peer, node, code;
} KernelBinderTraceEvent;

// Work lists (core/fs/binder.c, refactor/43-android-devices.md "Binder 的待办队列"): Linux's
// binder_work lists, as indices, since the records are shared by every host process of the
// instance. A work item is a reference: its kind in the top byte (event, transaction, node
// notice), its table index below. A list is named the same way: its kind (a process's todo, the
// asynchronous queue of the context manager's handle, a thread's todo, a thread's delivered
// synchronous requests, a node's asynchronous queue) and its owner's index. An item is in at most
// one list at a time and its link names that list.
typedef struct {
    uint32_t head, tail;
} KernelBinderList;

typedef struct {
    uint32_t list, prev, next;
} KernelBinderLink;

typedef struct {
    int32_t pid;
    uint32_t domain;
    uint64_t cookie, pointer;
    uint32_t flags, object_flags;
    uint32_t max_threads, requested_threads, started_threads;
    uint32_t mapped_size, async_used, buffer_hint;
    uint32_t waiting_threads; // its threads with KernelBinderThread.waiting set
    KernelBinderList todo;    // process work, oldest first (Linux's proc->todo)
    // One-way calls to the context manager's handle (handle 0 names no node here): queued behind
    // the one being delivered or held, as a node's async_todo.
    KernelBinderList async;
    uint8_t async_busy;
} KernelBinderProc;

typedef struct {
    uint32_t owner;
    uint32_t flags;
    uint64_t pointer, cookie;
    uint32_t strong_refs, weak_refs;
    uint32_t notices;
    int32_t notice_tid;
    uint64_t notice_sequence, generation;
    KernelBinderLink link;  // its pending notice in its owner's or a thread's todo
    KernelBinderList async; // one-way calls waiting for the one in flight (Linux's async_todo)
    uint8_t async_busy;     // a one-way call to it is queued or its buffer is live
} KernelBinderNode;

typedef struct {
    uint32_t proc, node, strong, weak;
    uint32_t death;
} KernelBinderRef;

typedef struct {
    uint32_t proc, node;
    uint64_t cookie;
    uint8_t state, clear_pending, orphan;
} KernelBinderDeath;

// A descriptor a transaction carries (BINDER_TYPE_FD, or one of a BINDER_TYPE_FDA): the file in
// flight (core/net/file_right.h), held by the transaction from its send until it is installed in
// the receiver or the transaction fails, and where in the payload its number goes. Taking,
// installing and letting go of a file ask the broker, which nobody does under the Binder lock
// (core/fs/binder.c, "Files in flight"): a transaction's files change hands under the lock and
// are worked on outside it.
typedef struct {
    KernelFileRight right;
    uint32_t offset;
    uint8_t array;
} KernelBinderFd;

typedef struct {
    uint32_t from, to;
    int32_t from_tid, to_tid;
    uint32_t code, flags, node, sender_uid;
    uint32_t data_size, offsets_size, extra_size, buffer_offset;
    uint32_t response_to, translated_objects;
    uint8_t state, one_way, buffer_live, buffer_reserved, fd_count;
    uint8_t target_held;
    uint8_t async_holder; // the one-way call that keeps its target's asynchronous queue busy
    uint16_t payload_blocks;
    uint32_t from_thread; // the sender's thread slot plus one, counting a synchronous request in flight
    KernelBinderLink link;
    uint32_t payload_block, async_charge;
    uint64_t sequence, parent_sequence;
    KernelBinderFd fds[KERNEL_BINDER_FDS];
} KernelBinderTransaction;

typedef struct {
    uint32_t proc, command;
    int32_t tid;
    uint64_t sequence;
    uint64_t pointer, cookie;
    KernelBinderLink link; // its todo list; while the slot is free, link.next chains the free slots
} KernelBinderEvent;

// A thread of a Binder process, found by (proc, tid) through the instance's hash.
typedef struct {
    uint32_t proc, looper;
    int32_t tid;
    uint8_t registered, waiting, parked, traced_wait;
    uint8_t need_return;        // its process closed a descriptor of the endpoint: its next read returns
    uint32_t hash_next;         // the next slot plus one in its bucket, or in the free chain
    uint32_t outgoing;          // its synchronous requests queued or delivered (awaiting a reply)
    KernelBinderList todo;      // thread work, oldest first (Linux's thread->todo)
    KernelBinderList incoming;  // synchronous requests delivered to it, by sequence (its transaction stack)
} KernelBinderThread;

#define KERNEL_BINDER_THREAD_BUCKETS KERNEL_BINDER_THREADS

// Pointer-free records shared by every process in the instance. IDs are table indices plus one.
typedef struct {
    _Atomic uint32_t lock, active;
    // A wait point outlives the endpoint occupying its slot. A close/reopen
    // can race the unlocked wake, so never reset its sequence or watch bits.
    KernelWakePoint changed[KERNEL_BINDER_PROCS];
    uint64_t wake_pending[(KERNEL_BINDER_PROCS + 63) / 64];
    uint64_t sequence;
    uint32_t managers[KERNEL_BINDER_DOMAINS];
    uint32_t manager_uids[KERNEL_BINDER_DOMAINS];
    uint8_t manager_uid_set[KERNEL_BINDER_DOMAINS];
    KernelBinderProc procs[KERNEL_BINDER_PROCS];
    uint32_t nodes_used; // high water mark, including holes
    KernelBinderNode nodes[KERNEL_BINDER_NODES];
    KernelBinderRef refs[KERNEL_BINDER_REFS];
    KernelBinderDeath deaths[KERNEL_BINDER_REFS];
    uint32_t events_used, event_free;   // high water mark; free slots plus one, chained
    KernelBinderEvent events[KERNEL_BINDER_EVENTS];
    uint32_t threads_used, thread_free; // the same for threads
    uint32_t thread_hash[KERNEL_BINDER_THREAD_BUCKETS];
    KernelBinderThread threads[KERNEL_BINDER_THREADS];
    uint64_t transaction_live[(KERNEL_BINDER_TRANSACTIONS + 63) / 64];
    // Slots plus one of the transactions that ended with files still in flight, chained through
    // link.next: all that is left of each is its files, which whoever lets go of the lock next
    // lets go of (binder.c, drain_retired), and only then is the slot free.
    uint32_t retired;
    KernelBinderTransaction transactions[KERNEL_BINDER_TRANSACTIONS];
    uint32_t payload_hint;
    uint8_t payload_used[HOST_BINDER_ARENA_BYTES / HOST_BINDER_ARENA_BLOCK];
    unsigned char payloads[HOST_BINDER_ARENA_BYTES];
    uint64_t trace_next, node_generation;
    uint8_t trace_enabled;
    uint64_t trace_counts[KERNEL_BINDER_TRACE_FAIL + 1];
    KernelBinderTraceEvent trace[KERNEL_BINDER_TRACE_EVENTS];
} KernelBinder;

void kernel_binder_process_gone(struct Instance *instance, int32_t pid);
void kernel_binder_thread_gone(struct Instance *instance, int32_t pid, int32_t tid);

#endif
