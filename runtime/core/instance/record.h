#ifndef VMIA_CORE_RECORD_H
#define VMIA_CORE_RECORD_H

// Self-contained, little-endian recording. No host pointers, guest buffers or locks.
// The reader rejects other versions and layouts before interpreting any records.
#include <stdint.h>
#include "core/instance/record_mm.h"

enum { RECORD_VERSION = 1, RECORD_SHARDS = 64, RECORD_CAPACITY = 2048, RECORD_TASKS = 8192, RECORD_DELIVERIES = 4096 };
#define RECORD_MAGIC UINT64_C(0x3145434152544d56)

typedef enum {
    REC_NONE, REC_START, REC_NAME, REC_EXEC, REC_EXIT,
    REC_ENTER, REC_RETURN, REC_RETRY, REC_BLOCK, REC_UNBLOCK,
    REC_PARK, REC_HOLD, REC_READY, REC_RUN, REC_YIELD, REC_LEND, REC_HV, REC_HV_EXIT,
    REC_FUTEX_WAIT, REC_FUTEX_WAKE, REC_FUSE,
    REC_BINDER_OPEN, REC_BINDER_CLOSE, REC_BINDER_QUEUE, REC_BINDER_DELIVER,
    REC_BINDER_REPLY, REC_BINDER_FREE, REC_BINDER_NOTICE, REC_BINDER_REF,
    REC_BINDER_DEATH, REC_BINDER_WAIT, REC_BINDER_FAIL, REC_BINDER_NOTIFY,
    REC_BINDER_NOTICE_QUEUE, REC_MACH_SEND, REC_MACH_RECEIVE, REC_MACH_WAIT, REC_WORKQUEUE,
    REC_MACH_ROUTE, REC_PSI, REC_OOM_ADJ, REC_WAKE_LOCK, REC_WAKE_UNLOCK, REC_WAKE_STATS,
    REC_LIMIT, REC_SLICE, REC_WAKE_SOURCE, REC_MAPPING, REC_EXECUTION, REC_VMA,
    REC_MACH_WAKE, REC_MACH_LOCKED,
    REC_MEMBER_START, REC_MEMBER_EXIT, REC_INSTANCE_STOP, REC_MEMBER_TERMINATE, REC_SUPERVISOR_EXIT,
    REC_WORKER_END, REC_EXIT_DETAIL, REC_COUNT
} RecordKind;
// Host observations use host PIDs and native signal numbers. They are
// history only, never guest tasks or wait dependencies.
enum {
    REC_HOST_START, REC_HOST_EXIT, REC_HOST_SIGNAL, REC_HOST_DUMP, REC_HOST_WAIT_ERROR,
    REC_HOST_CONTROL, REC_HOST_CLEANUP, REC_HOST_INTERRUPT, REC_HOST_ERROR, REC_HOST_BOOT_END, REC_HOST_KILL,
    REC_HOST_SUPERVISOR_LOST, REC_HOST_LIFETIME_ERROR, REC_HOST_GUEST_END, REC_HOST_GUEST_SIGNAL,
    REC_HOST_UNSPECIFIED, REC_HOST_MEMORY, REC_HOST_CODE_SIGNATURE, REC_HOST_DECRYPT
};
// Stable wire IDs. Append new pools, never renumber existing ones.
typedef enum {
    POOL_UNKNOWN, POOL_BINDER_NODES, POOL_BINDER_REFS, POOL_BINDER_EVENTS,
    POOL_BINDER_TX, POOL_BINDER_MAP, POOL_BINDER_ASYNC, POOL_BINDER_ARENA,
    POOL_MOUNT_NAMESPACES, POOL_WAKE_SOURCES, POOL_BINDER_THREADS, POOL_BINDER_DEATHS,
    POOL_NET_ACCOUNTS, POOL_COUNT
} RecordPool;
enum { REC_LINUX_ARM = 1, REC_LINUX_X86, REC_DARWIN };
enum { REC_ONEWAY = 1, REC_REPLY = 2, REC_INTERRUPT = 4 };
enum { REC_SLICE_YIELD, REC_SLICE_PARK, REC_SLICE_HOLD, REC_SLICE_QUANTUM, REC_SLICE_KICK, REC_SLICE_SERVICE };
enum { REC_WORD = 1, REC_TIMER, REC_SIGNAL, REC_STOP, REC_IO };

typedef struct {
    uint64_t time, identity, process, call, entered, wait, since, deadline;
    union {
        struct { uint64_t object, transaction, parent; };
        struct { int32_t supervisor, member, signal, sender, observer; } host;
        struct { uint64_t used, capacity, requested; } limit;
        struct { uint64_t cpu_ns, queue_ns, sync_ns; } slice;
        struct { uint64_t calls, bytes, elapsed_ns; } mapping;
        struct { uint64_t calls, probes, collisions; } vma;
        struct { uint64_t wall_ns, cpu_ns, total_cpu_ns; } execution;
    };
    uint64_t pc;
    int64_t result;
    int32_t pid, tid, peer_pid, peer_tid, number, worker;
    uint32_t kind, abi, code, flags, resource, reason;
    char comm[16];
} RecordEvent;

typedef struct {
    uint64_t version; // odd during a write, even after release, zero if empty
    uint64_t owner;
    RecordEvent event;
} RecordSlot;

typedef struct {
    uint64_t next, lost;
    RecordSlot slots[RECORD_CAPACITY];
} RecordShard;

typedef struct KernelRecording {
    uint64_t magic, version, size, session, origin, wall;
    uint64_t dropped_states, fallback_identity, local_mach;
    uint32_t full, filter_tid;
    RecordSlot states[RECORD_TASKS];
    // A service may still own a request after its delivery has left the history.
    RecordSlot deliveries[RECORD_DELIVERIES];
    RecordShard shards[RECORD_SHARDS];
} KernelRecording;

// Private to the task. Only its running thread or the scheduler owning the
// non-running task may write. Freshly forked tasks rebind before publishing.
typedef struct {
    KernelRecording *log;
    RecordSlot *state;
    RecordEvent current;
    uint64_t calls, waits, dispatch_calls;
    uint64_t dispatch, queue_ns, sync_start, sync_ns;
    uint64_t engine_start, engine_cpu_start, engine_ns, engine_cpu_ns;
    uint64_t map_calls, map_bytes, map_ns;
    uint32_t map_failures, map_batches, engine_entries, engine_invalid;
    int parked, defer;
} TaskRecording;

const char *record_syscall_name(unsigned abi, int number);
// A producer is scoped to a running dispatch. Host relays and idle
// workers must not be attributed to the last task that used the worker.
typedef struct {
    uint64_t session, identity;
    int32_t pid, tid;
} RecordProducer;
extern _Thread_local RecordProducer record_producer;
struct KernelTask;
void record_vma(struct KernelTask *task, const struct MmMetrics *metrics);
void record_mapping(struct KernelTask *task, uint64_t bytes, uint64_t elapsed_ns, int batch, int success);
void record_bind(struct KernelTask *task, uint64_t identity);
void record_end(struct KernelTask *task);
void record_slice(struct KernelTask *task, uint64_t cpu_ns, unsigned outcome, unsigned depth);
void record_enter(struct KernelTask *task, unsigned abi, int number, uint64_t pc);
void record_return(struct KernelTask *task, int64_t result, int exiting);
void record_step(struct KernelTask *task, RecordKind kind, int64_t value);
void record_limit(struct KernelTask *task, RecordPool pool, uint64_t used, uint64_t capacity,
                  uint64_t requested, int error);
void record_ipc(struct KernelTask *task, RecordKind kind, uint64_t object, uint64_t transaction,
                uint64_t parent, int peer_pid, int peer_tid, uint32_t code, int result, unsigned flags);

#endif
