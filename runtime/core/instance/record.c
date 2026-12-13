#include "core/instance/record.h"
#include "core/instance/record_ring.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "core/task/clock.h"
#include "core/linux_errno.h"
#include <stddef.h>
#include <string.h>

static uint64_t process_identity(KernelTask *task, uint64_t identity) {
    if (task->process->pid == task->tid) return identity;
    KernelProcessTable *table = task->process->instance->processes;
    _Atomic uint32_t *work = table ? kernel_ptable_work(table, task->process->pid) : NULL;
    if (!work) return 0;
    KernelPidRecord *record = (KernelPidRecord *)((char *)work - offsetof(KernelPidRecord, work));
    return record->identity;
}

void record_bind(KernelTask *task, uint64_t identity) {
    TaskRecording *r = &task->record;
    if (r->defer) return;
    KernelRecording *log = task->process && task->process->instance ? task->process->instance->record : NULL;
    if (!log || task->tid <= 0 || (log->filter_tid && log->filter_tid != (uint32_t)task->tid)) {
        if (r->log) *r = (TaskRecording){0};
        return;
    }
    if (r->log == log && r->current.tid == task->tid && (!identity || r->current.identity == identity)) return;
    if (!identity) identity = (UINT64_C(1) << 63) | __atomic_add_fetch(&log->fallback_identity, 1, __ATOMIC_RELAXED);
    *r = (TaskRecording){.log = log, .current = {.identity = identity, .process = process_identity(task, identity),
                          .pid = task->process->pid, .tid = task->tid, .worker = -1}};
    record_claim_state(r);
    record_step(task, REC_START, 0);
}

void record_end(KernelTask *task) {
    TaskRecording *r = &task->record;
    if (!r->log) return;
    record_step(task, REC_EXIT, 0);
    if (r->state) __atomic_store_n(&r->state->owner, 0, __ATOMIC_RELEASE);
    *r = (TaskRecording){0};
}

void record_enter(KernelTask *task, unsigned abi, int number, uint64_t pc) {
    TaskRecording *r = &task->record;
    RecordEvent *e = &r->current;
    if (r->parked && e->call) {
        r->parked = 0;
        record_step(task, REC_RETRY, 0);
        return;
    }
    e->call = ++r->calls;
    e->abi = abi;
    e->number = number;
    e->pc = pc;
    e->entered = host_clock_monotonic_ns();
    e->wait = e->since = e->deadline = 0;
    e->object = e->parent = e->transaction = 0;
    e->peer_pid = e->peer_tid = 0;
    e->resource = e->reason = e->flags = e->code = 0;
    e->kind = REC_ENTER;
    e->time = e->entered;
    e->result = 0;
    record_update(r, r->log->full);
}

void record_return(KernelTask *task, int64_t result, int exiting) {
    TaskRecording *r = &task->record;
    if (!r->log) return;
    if (exiting) {
        record_end(task);
        return;
    }
    if (!r->current.call) return;
    if (result == KERNEL_PARK) {
        r->parked = 1;
        return;
    }
    RecordEvent *e = &r->current;
    e->kind = REC_RETURN;
    if (result == -LINUX_EINTR) e->flags |= REC_INTERRUPT;
    e->result = result;
    e->time = host_clock_monotonic_ns();
    if (r->log->full || e->wait || e->transaction) record_emit(r, e);
    e->entered = e->call = e->wait = e->since = e->deadline = 0;
    e->object = e->transaction = e->parent = e->pc = 0;
    e->peer_pid = e->peer_tid = e->number = 0;
    e->resource = e->reason = e->flags = e->code = 0;
    record_update(r, 0);
}

void record_step(KernelTask *task, RecordKind kind, int64_t value) {
    TaskRecording *r = &task->record;
    if (!r->log) return;
    RecordEvent *e = &r->current;
    e->kind = kind;
    e->time = host_clock_monotonic_ns();
    e->result = value;
    switch (kind) {
    case REC_UNBLOCK:
        if (r->sync_start) r->sync_ns += e->time - r->sync_start;
        r->sync_start = 0;
        break;
    case REC_BLOCK:
        if (r->dispatch) r->sync_start = e->time;
        e->wait = ++r->waits;
        e->since = e->time;
        break;
    case REC_PARK: case REC_HOLD:
        e->since = e->time;
        e->deadline = value > 0 ? (uint64_t)kernel_clock_to_host(KERNEL_CLOCK_MONOTONIC, value) : 0;
        break;
    case REC_READY:
        e->reason = (unsigned)value;
        // The history interval ends here. Live state and REC_RUN instead
        // measure time queued for dispatch, starting at this transition.
        record_emit(r, e);
        e->since = e->time;
        record_update(r, 0);
        return;
    case REC_YIELD:
        e->reason = 0;
        e->since = e->time;
        break;
    case REC_RUN:
        r->dispatch = e->time;
        r->queue_ns = e->since && e->time >= e->since ? e->time - e->since : 0;
        r->sync_start = r->sync_ns = 0;
        e->worker = (int)value;
        break;
    case REC_START: case REC_NAME: case REC_EXEC:
        memcpy(e->comm, task->comm, sizeof(e->comm));
        break;
    default: break;
    }
    record_update(r, 1);
}

// History only: preserve a parked syscall's live dependency and wait identity.
void record_slice(KernelTask *task, uint64_t cpu_ns, unsigned outcome, unsigned depth) {
    TaskRecording *r = &task->record;
    if (!r->log || !r->dispatch) return;
    RecordEvent e = r->current;
    e.kind = REC_SLICE;
    e.time = host_clock_monotonic_ns();
    e.since = r->dispatch;
    e.slice.cpu_ns = cpu_ns;
    e.slice.queue_ns = r->queue_ns;
    e.slice.sync_ns = r->sync_ns;
    e.code = outcome;
    e.flags = depth;
    e.peer_pid = e.peer_tid = e.reason = e.resource = 0;
    e.result = 0;
    record_emit(r, &e);
    r->dispatch = 0;
}

// Capture the allocator's observation without changing the task's wait edge.
// Occupancy and the request use the same units, including allocator rounding.
void record_limit(KernelTask *task, RecordPool pool, uint64_t used, uint64_t capacity,
                  uint64_t requested, int error) {
    if (!task || !task->record.log) return;
    TaskRecording *r = &task->record;
    RecordEvent e = r->current;
    e.time = host_clock_monotonic_ns();
    e.kind = e.resource = REC_LIMIT;
    e.code = pool;
    e.limit.used = used;
    e.limit.capacity = capacity;
    e.limit.requested = requested;
    e.flags = e.reason = 0;
    e.peer_pid = e.peer_tid = 0;
    e.result = error;
    record_emit(r, &e);
}

void record_ipc(KernelTask *task, RecordKind kind, uint64_t object, uint64_t transaction,
                uint64_t parent, int peer_pid, int peer_tid, uint32_t code, int result, unsigned flags) {
    TaskRecording *r = &task->record;
    RecordEvent e = r->current;
    e.time = host_clock_monotonic_ns();
    e.kind = e.resource = kind;
    e.object = object;
    e.transaction = transaction;
    e.parent = parent;
    e.peer_pid = peer_pid;
    e.peer_tid = peer_tid;
    e.code = code;
    e.result = result;
    e.flags = flags;
    record_emit(r, &e);
    if (kind == REC_FUTEX_WAIT || kind == REC_FUSE || kind == REC_MACH_WAIT ||
        kind == REC_BINDER_WAIT || (kind == REC_BINDER_QUEUE && !(flags & REC_ONEWAY))) {
        r->current = e;
        record_update(r, 0);
    }
}
