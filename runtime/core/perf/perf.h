#ifndef ELF_RUNTIME_CORE_PERF_H
#define ELF_RUNTIME_CORE_PERF_H

// Linux's perf events (perf_event_open(2); refactor/perf-events.md): the system call tracepoints
// (raw_syscalls:sys_enter and sys_exit, syscalls:sys_enter_NAME), sampled into rings the guest
// maps, and the software counters (task-clock, cpu-clock, page-faults, context-switches, and those
// that stay 0). No hardware event: a guest's CPU is the engine's model, never the host's PMU, so
// cycles and instructions answer ENOENT, as Linux does in a virtual machine without one.
//
// Scope. An event is the instance's (KSCOPE_INSTANCE): the process that opens it, the tasks it
// counts and the processes that inherit its descriptor are processes of one instance, each a host
// process. Its record (KernelPerfEvent) is in memory every process of the instance maps
// (KernelPerfShared: KernelInstanceShared.perf, or a host's own shared memory where the process has
// no instance); its ring is a host memory object (core/host_memory.h), made at its first mmap, that
// each process maps once it needs it; a reader sleeps on the event's wake point
// (core/event/wake.h), which producers ring only when the ring passes its wake-up mark
// (wakeup_events, or the watermark), or when the event ends.
//
// Cost. Nothing exists until the first perf_event_open: the records are zeroed memory nobody
// touched. Each system call reads one word (kernel_perf_tasks) and goes on. While it is not zero,
// a call goes a way out of line that compares the table's generation, on the gate's cache line,
// with the one its task's own list of events (KernelPerfTask) was made at: a task no event counts
// goes on there, with no lock and no hook. A task that is counted writes its samples without a
// lock: it reserves room by a compare-and-swap of the ring's head, copies, and publishes data_head
// once no writer of the ring is between its reservation and its copy; a full ring counts the
// sample lost and writes PERF_RECORD_LOST once there is room again.
//
// Lifetime. An event lives while a descriptor of it is open in some process (its holders: fork
// adds the child, close and a process's end take it away). Its ring's name then goes back to the
// host; the memory object lasts until every process that maps it lets go (the guest's mappings, and
// the producers' views, which a process drops at its next system call).
//
// Snapshots refuse while an instance has live events (kernel_perf_busy).

#include "core/perf/perf_abi.h"
#include "core/event/wake.h"
#include "core/guest.h"
#include "core/host_sync.h"
#include "core/task/cred.h"

#include <stdatomic.h>
#include <stdint.h>

struct KernelTask;
struct KernelProcess;
struct KernelProcessTable;
struct GuestFdTable;

enum {
    // Live events of an instance: perf_event_open fails with ENFILE beyond.
    KERNEL_PERF_EVENTS = 256,
    // Events one task is counted by, its own and those it inherited: more are not seen by it.
    KERNEL_PERF_TASK_EVENTS = 16,
    // Processes that hold one event's descriptor: a fork child beyond has it closed.
    KERNEL_PERF_HOLDERS = 16,
    // System call numbers a filter can name, and pids it can name.
    KERNEL_PERF_SYSCALLS = 1024,
    KERNEL_PERF_FILTER_PIDS = 8,
    // The largest ring a guest may map.
    KERNEL_PERF_RING_MAX = 64 * 1024 * 1024,
};

// The words the hooks read before anything else, each a count of live events. `tasks`: events
// that count or sample tasks (each system call reads it); `software`: software counters of tasks
// (a task that blocks, or faults, reads it); `live`: every event. And `generation`, which moves
// with every event made or gone: a task's list made at another is stale. Where the instance's
// shared memory begins (KernelInstanceShared.perf_gate), so that reading it touches no page of its
// own; alone on its cache line, which only events coming and going write.
typedef struct {
    _Alignas(64) _Atomic uint32_t tasks;
    _Atomic uint32_t software;
    _Atomic uint32_t live;
    _Atomic uint32_t generation;
} KernelPerfGate;

// What an event counts (KernelPerfEvent.kind).
typedef enum {
    KERNEL_PERF_SYS_ENTER = 1, // raw_syscalls:sys_enter, syscalls:sys_enter_NAME
    KERNEL_PERF_SYS_EXIT,      // raw_syscalls:sys_exit
    KERNEL_PERF_TASK_TIME,     // task-clock, and cpu-clock of a task: the host thread's CPU time
    KERNEL_PERF_FAULTS,        // page-faults
    KERNEL_PERF_FAULTS_MIN,    // minor-faults
    KERNEL_PERF_FAULTS_MAJ,    // major-faults
    KERNEL_PERF_SWITCHES,      // context-switches: each time the task blocks
    KERNEL_PERF_WALL_TIME,     // cpu-clock or task-clock of a CPU (pid -1): the time it is enabled
    KERNEL_PERF_ZERO,          // cpu-migrations, alignment-faults, emulation-faults, dummy
} KernelPerfKind;

// A ring: what the guest maps of an event (a page of metadata, then a power of two of data pages),
// as the producers see it.
typedef struct {
    // Nonzero once it exists, unique and never reused: what a process's view of it is keyed by.
    _Atomic uint64_t serial;
    int64_t object;          // the host's name of its memory object (KernelPerfHost.ring_open)
    uint64_t length;         // what the guest maps
    uint64_t page;           // the guest's page size: where the data begins
    uint64_t data_size;
    uint64_t watermark;      // bytes between wake-ups
    _Atomic uint64_t head;      // reserved up to here
    _Atomic uint64_t published; // data_head: written up to here
    _Atomic uint64_t announced; // data_head when readers were last woken: poll's POLLIN
    _Atomic uint64_t wakeup;    // the last watermark passed
    _Atomic uint64_t lost;      // samples dropped since the last PERF_RECORD_LOST
    _Atomic uint32_t nest;      // writers between their reservation and its publication
    _Atomic uint32_t pending;   // a wake-up is due at the next publication
    _Atomic uint32_t events;    // samples since the last wakeup_events wake-up
    _Atomic uint32_t paused;    // PERF_EVENT_IOC_PAUSE_OUTPUT
} KernelPerfRing;

// One event, in the shared table. Free when `id` is 0; its fields change only while it is.
typedef struct {
    // What a task's lookup reads first, and again after the rest.
    _Atomic uint64_t id;    // unique in the instance, never reused
    int32_t target;         // the tid it counts; 0: every task (pid -1)
    int32_t target_pid;     // that thread's process, 0 for none
    int32_t cpu;            // -1, or the CPU it counts on: tasks only run on 0 (getcpu says so)
    uint16_t trace_type;    // a tracepoint's id: the common_type of its records
    uint8_t kind;           // KernelPerfKind
    uint8_t inherit;        // attr.inherit: the tasks its tasks create count too
    uint64_t sample_type, read_format, attr_flags;
    uint32_t wakeup_events;    // samples between wake-ups; 0 with attr.watermark
    uint32_t wakeup_watermark; // bytes between wake-ups with attr.watermark
    _Atomic uint32_t enabled;
    _Atomic uint32_t exec_pending; // enable_on_exec, not used yet
    _Atomic uint32_t ended;        // its target ended: POLLHUP
    // PERF_EVENT_IOC_SET_OUTPUT: the event (index + 1, and its id) whose ring its samples go to.
    _Atomic uint32_t output;
    _Atomic uint64_t output_id;
    _Atomic uint64_t period;       // a sample each `period` hits; 0 counts without sampling
    _Atomic uint64_t count, hits, lost_total;
    _Atomic uint64_t enabled_ns;   // time enabled before the current stretch
    _Atomic int64_t enabled_since; // when the current stretch began, 0 while disabled
    // PERF_EVENT_IOC_SET_FILTER (KERNEL_PERF_FILTER_*): a system call is sampled when its number's
    // bit is set (numbers beyond KERNEL_PERF_SYSCALLS: when `filter_beyond` is), and its thread is
    // one of `filter_pids` (_INCLUDE) or none of them (_EXCLUDE).
    _Atomic uint32_t filter;
    uint32_t filter_beyond;
    uint64_t filter_bits[KERNEL_PERF_SYSCALLS / 64];
    int32_t filter_pids[KERNEL_PERF_FILTER_PIDS];
    // The processes whose descriptor tables hold it, under the lock.
    uint32_t holder_count;
    int32_t holders[KERNEL_PERF_HOLDERS];
    KernelPerfRing ring;
    KernelWakePoint wake; // its readers': a ring that passes its mark, the end of its target
} KernelPerfEvent;

enum {
    KERNEL_PERF_FILTER_IDS = 1,
    KERNEL_PERF_FILTER_INCLUDE = 2,
    KERNEL_PERF_FILTER_EXCLUDE = 4,
};

// The instance's events (KernelInstanceShared.perf). Pointer-free; zeroed is empty.
typedef struct {
    _Atomic uint32_t lock; // changes of the records; never held across a host call
    _Atomic uint32_t used; // live records are below this index
    uint32_t next;         // where the next free record is looked for
    uint32_t reserved;
    uint64_t serial;       // the last event id or ring serial handed out
    KernelPerfEvent events[KERNEL_PERF_EVENTS];
} KernelPerfShared;

// The events a task is counted by (KernelTask.perf), which only the task reads and writes, as
// found in the table at `generation` for tid `tid`. A clone copies its creator's
// (kernel_task_clone), as a fork copies the whole task: a list made for another tid is a new
// task's, which keeps the inheriting events of its creator's (Linux's perf_event_init_task).
typedef struct {
    uint32_t generation;
    int32_t tid;
    uint8_t count;
    uint8_t reserved;
    uint16_t kinds;     // 1 << KernelPerfKind of each event: what the hooks look for
    uint16_t inherited; // bit i: entry i came from the creator
    uint16_t slot[KERNEL_PERF_TASK_EVENTS];
    uint64_t id[KERNEL_PERF_TASK_EVENTS];
    // What the host had counted of the thread when the counters last took their share, and when.
    int64_t cpu_mark;
    uint64_t minor_mark, major_mark;
    int64_t folded_at;
} KernelPerfTask;

// What permission to count another thread looks at (kernel_perf_open).
typedef struct {
    int32_t pid;    // the process the thread is of
    int32_t parent; // that process's parent
    int dumpable;
    KernelCredentials cred;
} KernelPerfTarget;

// What a host does for perf events. Members return 0 or a negative Linux errno.
typedef struct {
    // The lock of the records. NULL: the process table's lock words (kernel_ptable_lock_word),
    // which outlive a holder that is killed.
    void (*lock)(void *context, _Atomic uint32_t *word);
    void (*unlock)(void *context, _Atomic uint32_t *word);
    // Where there is no process table: the guest pid of this process, and the facts of thread `tid`
    // (-ESRCH for none).
    int32_t (*self)(void *context);
    int (*target)(void *context, int32_t tid, KernelPerfTarget *out);
    // A new host memory object (core/host_memory.h) for `length` bytes that every process of the
    // instance opens by its name *id (ring_open), and a handle of it in this process (*handle);
    // and the end of that name once its event is gone: processes that have the object keep it.
    int (*ring_create)(void *context, uint64_t length, int64_t *handle, int64_t *id);
    int (*ring_open)(void *context, int64_t id, int64_t *handle);
    void (*ring_release)(void *context, int64_t id);
} KernelPerfHost;

// This process's view of a ring.
typedef struct {
    _Atomic uint64_t serial;        // the ring's, 0 for none
    _Atomic(unsigned char *) bytes; // mapped in this process
    int64_t handle;
    uint64_t length;
} KernelPerfView;

typedef struct {
    unsigned char *bytes;
    uint64_t length;
    int64_t handle;
} KernelPerfRetired;

enum { KERNEL_PERF_RETIRED = 16 };

// A process's view of the instance's events.
typedef struct KernelPerf {
    KernelPerfGate *gate;
    KernelPerfShared *shared;
    const KernelPerfHost *host;
    void *context;
    struct KernelProcessTable *processes; // NULL: KernelPerfHost.self and .target
    KernelWake *wake;                     // NULL: a reader looks again every few milliseconds
    // Rings mapped in this process, by event index, under `views_lock` but for the producers'
    // look (serial, then bytes, then serial again). A view whose ring is gone waits in `retired`
    // until no thread of this process is writing a sample (`writers`).
    KernelMutex views_lock;
    _Atomic uint32_t writers;
    uint32_t view_count;
    uint32_t retired_count;
    uint32_t swept; // the generation the views were last checked at
    KernelPerfRetired retired[KERNEL_PERF_RETIRED];
    KernelPerfView views[KERNEL_PERF_EVENTS];
} KernelPerf;

// What the hooks read of this process, alone on its cache line: the gate of its instance (one of
// zeroes until a view is attached), and whether it maps rings it must let go of once their events
// end (KernelPerf.view_count).
typedef struct {
    _Alignas(64) KernelPerfGate *gate;
    uint32_t views;
} KernelPerfLocal;
extern KernelPerfLocal kernel_perf_local;

// Sets up `perf` over `gate` and `shared` and makes the gate this process's. `processes` may be
// NULL (then `host` has self and target); `wake` may be NULL.
void kernel_perf_attach(KernelPerf *perf, KernelPerfGate *gate, KernelPerfShared *shared, const KernelPerfHost *host,
                        void *context, struct KernelProcessTable *processes, KernelWake *wake);
// The view goes: the process's gate is no longer its gate (memory a format attached to and unmaps).
void kernel_perf_detach(KernelPerf *perf);
// The host of an instance with a broker (core/instance/instance.h): rings are held by the broker
// (Instance.hold_handle). `context` is the Instance.
extern const KernelPerfHost kernel_perf_instance_host;
// In a fork child that the host's fork copied: the views' lock.
void kernel_perf_forked(KernelPerf *perf);
// Process `pid` of the instance is gone: what it held goes, and the events of its tasks end.
void kernel_perf_process_gone(KernelPerf *perf, int32_t pid);

// The events `process` sees: its instance's, or the host's own (KernelProcess.perf); NULL for none.
KernelPerf *kernel_perf_of(const struct KernelProcess *process);
// Whether the instance has live events: a snapshot then refuses.
int kernel_perf_busy(const struct KernelProcess *process);

// perf_event_open(2), with the guest's arguments: a descriptor in `files`.
int64_t kernel_perf_open(struct KernelTask *task, struct GuestFdTable *files, const uint64_t args[6]);

// The hooks. A system call reads the gate (kernel_perf_tasks); only when it is set does it look
// at its task's list (kernel_perf_counted, of the task whose list is `list` and tid `tid`), and
// only when that may count it calls the enter and exit hooks, which sample it. A list up to date
// and empty counts nothing, unless this process has a view of a ring to let go of.
static inline uint32_t kernel_perf_tasks(void) {
    return atomic_load_explicit(&kernel_perf_local.gate->tasks, memory_order_relaxed) | kernel_perf_local.views;
}
static inline int kernel_perf_counted(const KernelPerfTask *list, int32_t tid) {
    return list->count || list->tid != tid || kernel_perf_local.views ||
           list->generation != atomic_load_explicit(&kernel_perf_local.gate->generation, memory_order_relaxed);
}
void kernel_perf_syscall_enter(struct KernelTask *task, const GuestSyscall *call);
void kernel_perf_syscall_exit(struct KernelTask *task, const GuestSyscall *call, int64_t result);
// The task is about to sleep in the host (kernel_block_begin): a context switch.
void kernel_perf_switch(struct KernelTask *task);
static inline void kernel_perf_block(struct KernelTask *task) {
    if (atomic_load_explicit(&kernel_perf_local.gate->software, memory_order_relaxed)) kernel_perf_switch(task);
}
// A fault the guest sees (a SIGSEGV or SIGBUS of its own access): a page fault.
void kernel_perf_guest_fault(struct KernelTask *task);
static inline void kernel_perf_fault(struct KernelTask *task) {
    if (atomic_load_explicit(&kernel_perf_local.gate->software, memory_order_relaxed)) kernel_perf_guest_fault(task);
}
// execve went past its point of no return (enable_on_exec), and a thread ends (its counters take
// their last share, and the events that count only it end).
void kernel_perf_exec(struct KernelTask *task);
void kernel_perf_task_exit(struct KernelTask *task);

#endif
