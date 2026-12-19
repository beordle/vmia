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

typedef struct {
    int32_t pid;
    uint32_t domain;
    uint64_t cookie, pointer;
    uint32_t flags, object_flags;
    uint32_t max_threads, requested_threads, started_threads;
    uint32_t mapped_size, async_used, buffer_hint;
} KernelBinderProc;

typedef struct {
    uint32_t owner;
    uint32_t flags;
    uint64_t pointer, cookie;
    uint32_t strong_refs, weak_refs, async_live;
    uint32_t notices;
    int32_t notice_tid;
    uint64_t notice_sequence, generation;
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
// the receiver or the transaction fails, and where in the payload its number goes.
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
    uint16_t payload_blocks;
    uint32_t payload_block, async_charge;
    uint64_t sequence, parent_sequence;
    KernelBinderFd fds[KERNEL_BINDER_FDS];
} KernelBinderTransaction;

typedef struct {
    uint32_t proc, command;
    int32_t tid;
    uint64_t sequence;
    uint64_t pointer, cookie;
} KernelBinderEvent;

typedef struct {
    uint32_t proc, looper;
    int32_t tid;
    uint8_t registered, waiting, parked, traced_wait;
} KernelBinderThread;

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
    uint64_t notices[(KERNEL_BINDER_NODES + 63) / 64];
    KernelBinderNode nodes[KERNEL_BINDER_NODES];
    KernelBinderRef refs[KERNEL_BINDER_REFS];
    KernelBinderDeath deaths[KERNEL_BINDER_REFS];
    KernelBinderEvent events[KERNEL_BINDER_EVENTS];
    KernelBinderThread threads[KERNEL_BINDER_THREADS];
    uint64_t transaction_live[(KERNEL_BINDER_TRANSACTIONS + 63) / 64];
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
