#ifndef ELF_RUNTIME_CORE_SCHED_SCHED_H
#define ELF_RUNTIME_CORE_SCHED_SCHED_H

// The M:1 and M:N scheduler (refactor/36-scheduler.md). A worker can run
// other tasks while a guest system call waits. What a
// thread waits for is never on a C stack: a system call that has to wait parks (core/event/park.h)
// and returns to the scheduler, a thread stopped at a safe point asks once and returns its
// KernelHoldWait (kernel_signal_hold). The scheduler keeps them, finds when each may go on, and
// runs another thread meanwhile.
//
// Which model a host gets is core's choice, by what the host can do (kernel_sched_model): a host
// that can block a thread keeps one host thread per guest thread, which waits where it is (1:1,
// every native host; nothing here runs there), and one that cannot gets this scheduler. The worker
// is the same either way: its slice ends where a 1:1 thread would have waited.
//
// A thread is in one of these states:
//   RUNNABLE  in the run queue, first in, first out;
//   PARKED    its system call returned KERNEL_PARK; its KernelPark says what it waits for: waiters
//             on queues (their blocker is signaled), host resources (KernelSchedHost.idle signals
//             the same blocker), a word (no longer `word_seen`), a deadline. A call waiting for its
//             process's other threads to end (execve's) or for a host to start its program (a vfork
//             child's) is a word wait like any;
//   HELD      stopped at a safe point (a freeze, a job control stop): its KernelHoldWait;
// and a signal the thread may take, or its end (another thread's execve), makes a parked or held
// thread look again: both change its process's signal_events. Waking a thread that has nothing yet
// costs one run again, which looks and parks again: a wake may be early, never lost.
//
// The time queue holds the deadlines of parked and held threads and the kernel's own timers
// (KernelSchedTimer), earliest first. When no thread can run, the scheduler hands the host the
// earliest deadline and the host resources parked calls wait for (kernel_sched_run, or the host's
// own loop over kernel_sched_step where it cannot block at all: a browser's event loop).
//
// What a 1:1 host gives a thread of the kernel's own is an entry here instead: a process's timers
// (core/task/timer.c) are a time queue entry, and the instance's relay, which waits for its
// doorbell (core/event/wake.c), a word watch (KernelSchedWatch). Both run between two slices, as
// their threads would have run beside the guest's.
//
// M:N workers share the queues under sched->lock. A worker runs its slice without
// that lock. A wait producer can therefore take it without a reverse dependency.

#include "core/event/park.h"
#include "core/host_sync.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelProcess;
struct KernelHostWait;

// What a host can do that decides the model (refactor/34-wasm.md section 6).
typedef struct KernelSchedCaps {
    unsigned can_block : 1;     // a host thread may block waiting (native; a browser Worker with Atomics.wait)
    unsigned shared_memory : 1; // memory shared between host threads (native; a cross-origin isolated page)
} KernelSchedCaps;

typedef enum {
    KERNEL_SCHED_IN_PLACE, // 1:1: each guest thread on a host thread of its own, waits where it is
    KERNEL_SCHED_M_TO_1,   // every guest thread of a process on one host thread: this scheduler
    KERNEL_SCHED_M_TO_N,   // several host threads/vCPUs sharing one scheduler with shared memory
} KernelSchedModel;

// Default model by host capability. Engines with a worker pool opt into M:N explicitly.
KernelSchedModel kernel_sched_model(KernelSchedCaps caps);

// Host resources one parked call waits for (KernelPark.natives), and the blocker to signal once
// any is ready.
typedef struct KernelSchedNative {
    struct KernelHostWait *waits;
    size_t count;
    KernelThreadBlocker *blocker;
} KernelSchedNative;

// The host's part: idle (required for blocking loops) + optional M:N hooks.
typedef struct KernelSchedHost {
    KernelSchedCaps caps;
    // Waits for the host: until a resource of `natives` is ready (the host then signals that
    // entry's blocker, kernel_blocker_signal), until the host has finished something it reports to
    // core meanwhile (a completion it signals a blocker for, kernel_exec_started), or until the
    // monotonic time `deadline_ns` (< 0: none; now or past: only looks). May return early.
    void (*idle)(void *context, const KernelSchedNative *natives, size_t count, int64_t deadline_ns);
    // Optional (M:N): preempt a worker currently running a slice (e.g. hv_vcpus_exit or atomic flag).
    void (*kick_worker)(void *context, uint32_t worker_id);
    // Optional (M:N): wake the single poller currently sleeping inside idle().
    void (*wake_poller)(void *context);
    // Permit a synchronous wait to lend its execution slot until the slice returns.
    // The host must yield that slice before returning to guest code.
    void (*ensure_workers)(void *context, size_t count);
    // Stable handle for HostThread.cpu_time while this guest owns the worker.
    uintptr_t (*cpu_worker)(void);
    size_t parallelism;
    void *context;
} KernelSchedHost;

// An entry of the time queue: fire(timer) runs once the monotonic time reaches deadline_ns, between
// two slices. The kernel's timers (core/task/timer.c) are to be ones, without a host thread.
typedef struct KernelSchedTimer {
    int64_t deadline_ns;
    void (*fire)(struct KernelSchedTimer *timer);
    struct KernelSchedTimer *next;
    int queued;
    unsigned firing; // calls of `fire` under way, which other workers may make
} KernelSchedTimer;

// A word watch: fire(watch) runs between two slices once *word is no longer `seen`, and the watch
// leaves the scheduler (the callback adds it again to go on watching). What a 1:1 host's thread of
// the kernel's own would sleep on with KernelWakeHost.wait, or a host's futex.
typedef struct KernelSchedWatch {
    _Atomic uint32_t *word;
    uint32_t seen;
    void (*fire)(struct KernelSchedWatch *watch);
    struct KernelSchedWatch *next;
    int queued;
} KernelSchedWatch;

typedef enum {
    KERNEL_THREAD_RUNNABLE,
    KERNEL_THREAD_RUNNING,
    KERNEL_THREAD_PARKED,
    KERNEL_THREAD_HELD,
} KernelThreadState;

// How a slice of a thread ended (KernelSchedRun).
typedef enum {
    KERNEL_SLICE_YIELD,  // its time was up, or it gave the host thread up (sched_yield): runnable
    KERNEL_SLICE_PARKED, // its system call returned KERNEL_PARK
    KERNEL_SLICE_HELD,   // kernel_signal_hold returned 1 and filled the thread's `hold`
    KERNEL_SLICE_GONE,   // the thread ended and left its process (kernel_task_unlink)
} KernelSliceEnd;

struct KernelSched;

// The scheduler's record of a thread, which the worker owns, in whatever it keeps of the thread.
typedef struct KernelSchedThread {
    struct KernelTask *task;
    KernelThreadState state;
    // HELD: what kernel_signal_hold said to wait for; the worker passes it to kernel_signal_hold.
    KernelHoldWait hold;
    // PARKED and HELD: the process's signal_events when it stopped; a change wakes it.
    uint32_t signals_seen;
    unsigned blocked : 1; // between kernel_block_begin and kernel_block_end: S in /proc
    unsigned lent : 1;    // waiting on a host stack, or unwinding that call
    unsigned slice_reason; // optional reason supplied by the execution engine
    unsigned polled : 1; // poller holds the native wait storage
    unsigned due : 1;     // its deadline passed
    uint32_t worker_id;   // worker running this thread while state == KERNEL_THREAD_RUNNING
    uint64_t slice;       // RUNNING: the number of its slice (KernelSched.slices_begun)
    // The worker this thread may run on, plus one; 0: any. A host pins a thread whose state one
    // worker holds and the others cannot reach: worker 0 owns the browser's GPU handles, and a
    // native wasm guest's thread lives in the instance of the worker that first ran it.
    uint32_t pinned;
    int64_t pinned_until; // monotonic ns: then it may run on any again; 0: until it is unpinned
    KernelSchedTimer timer;
    // Its place in the run queue (refactor/36-scheduler.md section 3): the CPU time it is charged
    // with, never far behind the others', and what it has run of its turn, charged when the turn ends.
    uint64_t virtual_ns, turn_ns;
    uint64_t cpu_ns;  // the time its slices took, but for what it waited having lent its worker
    unsigned gave_up; // it gave the rest of its turn up (kernel_sched_give_up)
    unsigned untaken; // so many of its last turns, short ones, it gave up with nobody to take the next
    struct KernelSched *sched;
    struct KernelSchedThread *next, *prev;
    struct KernelSchedThread *passive_next, **passive_link;
    struct KernelSchedThread *native_next, **native_link;
    // Set with release semantics by kernel_sched_step_worker once KERNEL_SLICE_GONE teardown
    // will no longer touch this thread; M:N workers must wait for this before freeing the thread.
    _Atomic int gone_done;
} KernelSchedThread;

static inline void kernel_sched_pin(KernelSchedThread *thread, uint32_t worker_id) {
    thread->pinned = worker_id + 1;
    thread->pinned_until = 0;
}
// The same until `until_ns`: a thread whose calls ask for what one worker has stays by it while they
// come one after another, and runs on any once they stopped. A pin that has no end stays as it is.
static inline void kernel_sched_pin_until(KernelSchedThread *thread, uint32_t worker_id, int64_t until_ns) {
    if (thread->pinned && !thread->pinned_until) return;
    thread->pinned = worker_id + 1;
    thread->pinned_until = until_ns;
}
static inline void kernel_sched_unpin(KernelSchedThread *thread) { thread->pinned = 0, thread->pinned_until = 0; }
static inline int kernel_sched_may_run_on(const KernelSchedThread *thread, uint32_t worker_id, int64_t now_ns) {
    return !thread->pinned || thread->pinned == worker_id + 1 ||
           (thread->pinned_until && thread->pinned_until <= now_ns);
}

// The worker runs `thread` for one slice: where it was preempted, or its parked call again (the
// same system call: the dispatcher settles the park, kernel_park_resume), or its hold again
// (kernel_signal_hold with thread->hold). With no kernel lock held when it returns.
typedef KernelSliceEnd (*KernelSchedRun)(void *context, KernelSchedThread *thread);

typedef struct KernelSched {
    const KernelSchedHost *host;
    KernelSchedRun run;
    void *run_context;
    KernelMutex lock;
    KernelCond wakeup;
    KernelSchedThread *runnable, *runnable_tail; // the run queue, the least virtual_ns first
    uint64_t virtual_ns;                         // the most any thread had as it was picked to run
    KernelSchedThread *running_list;             // threads currently executing on workers
    KernelSchedThread *waiting[64]; // process hash, matched against signal_events
    _Atomic uint64_t signals_pending;
    KernelSchedThread *passive; // words and uninstrumented waits
    KernelSchedThread *native_waits; // visited only by the host poller
    KernelSchedTimer *timers;                    // the time queue, earliest first
    KernelSchedWatch *watches;                   // the word watches
    size_t threads;
    size_t running;
    size_t lent;
    size_t workers_active;
    _Atomic size_t runnable_count;
    int poller_active;
    KernelSchedNative *natives;
    size_t native_capacity;
    _Atomic unsigned slices; // since the host was last asked for what it finished
    uint64_t slices_begun;          // of all threads: a slice's number
    _Atomic uint32_t slices_ended;  // what kernel_sched_barrier waits by
    // A freeze the scheduler carries out (kernel_sched_freeze).
    struct KernelProcess *freezing;
    void (*frozen)(void *context, struct KernelProcess *process);
    void *frozen_context;
} KernelSched;

void kernel_sched_init(KernelSched *sched, const KernelSchedHost *host, KernelSchedRun run, void *context);
void kernel_sched_destroy(KernelSched *sched);
// Called by the running task after dropping its syscall locks for a synchronous
// wait whose completion can require another thread on this same scheduler.
void kernel_sched_lend_worker(struct KernelTask *task);

// `thread` runs `task` from now on, runnable; task->sched names it, so its calls park out
// (core/syscall.c).
void kernel_sched_add(KernelSched *sched, KernelSchedThread *thread, struct KernelTask *task);

// One decision: fires the timers that are due and the watches whose word moved, moves the threads whose wait is over to the run
// queue, ends a freeze whose threads all stopped, and runs the first runnable thread for a slice.
// 1: a slice ran. 0: no thread can run; *deadline_ns is when one may next (< 0: only the host can
// tell), and kernel_sched_natives what the host is to watch till then. -1: no thread is left.
int kernel_sched_step(KernelSched *sched, int64_t *deadline_ns);
// M:N variant of kernel_sched_step tagged with the caller's worker_id.
int kernel_sched_step_worker(KernelSched *sched, uint32_t worker_id, int64_t *deadline_ns);
// The host resources the parked calls wait for, for KernelSchedHost.idle; valid until the next step.
const KernelSchedNative *kernel_sched_natives(KernelSched *sched, size_t *count);
// Steps until no thread is left, waiting in KernelSchedHost.idle whenever none can run, and asking it
// what it finished (a deadline of now) every so many slices while some can. For a host that may
// block its one thread (a wasm runtime with synchronous I/O, a native test).
void kernel_sched_run(KernelSched *sched);
// M:N worker loop: multiple host threads/vCPUs call this concurrently with distinct worker_id.
// Uses a single-poller model: at most one idle worker calls host->idle(); other idle workers sleep
// on sched->wakeup until work arrives or all threads exit.
void kernel_sched_run_worker(KernelSched *sched, uint32_t worker_id);
// The running thread has nothing to do until another has run: its sched_yield, or a loop that waits
// for a word to change (PAUSE, YIELD). Its turn ends with its slice, and every thread that can run
// now runs before it. Only the thread's own host thread calls it.
void kernel_sched_give_up(KernelSchedThread *thread);
// Lock-free hint: nonzero if other runnable threads are waiting.
int kernel_sched_has_runnable(const KernelSched *sched);
// Whether a running worker must return to the scheduler so queued threads or events can advance.
int kernel_sched_needs_service(KernelSched *sched);
// At a wall timer interrupt, how much of the CPU quantum can still run?
uint64_t kernel_sched_remaining(KernelSchedThread *thread, uint64_t budget_ns, uint64_t used_ns);
// The signal path only publishes an epoch hint. It cannot acquire locks.
void kernel_sched_signal_changed(KernelSched *sched, const struct KernelProcess *process);
void kernel_sched_blocker_ready(void *context, uint32_t events);
// Wakes idle workers and the poller (e.g. after a cross-thread futex wake or external signal).
void kernel_sched_notify(KernelSched *sched);
// Every thread of `task`'s process (`all`: of the scheduler) that runs a slice now executes a full
// memory barrier: it ends the slice, and the scheduler's lock is one. Threads that do not run have
// passed it. 0, or KERNEL_PARK while one still runs that slice: the call is made again then, with
// no lock of the kernel's held meanwhile, so that two threads that ask at once do not wait for each
// other. Uninterruptible, as membarrier is.
int64_t kernel_sched_barrier(struct KernelTask *task, int all);
// Shows each thread and its state, for a look at an instance that does not go on (Linux's sysrq-t).
// Under the scheduler's lock unless another holds it, which the look must survive too: `show` only
// reads. Returns whether it got the lock.
int kernel_sched_show(KernelSched *sched, void (*show)(void *context, const KernelSchedThread *thread), void *context);
// Preempts all workers currently running threads of `process` (NULL: all processes).
void kernel_sched_kick(KernelSched *sched, const struct KernelProcess *process);

// Adds `timer` to the time queue, or moves it, to fire at `deadline_ns`; cancels it.
void kernel_sched_timer_add(KernelSched *sched, KernelSchedTimer *timer, int64_t deadline_ns,
                            void (*fire)(KernelSchedTimer *timer));
void kernel_sched_timer_cancel(KernelSched *sched, KernelSchedTimer *timer);

// Before `timer` is freed: takes it off the queue, and waits until no other worker is in its `fire`.
// The caller holds no lock that `fire` takes, and is not called by it.
void kernel_sched_timer_end(KernelSched *sched, KernelSchedTimer *timer);

// Adds `watch` (or moves it) to fire once *word is no longer `seen`, which may be at once; cancels it.
void kernel_sched_watch_add(KernelSched *sched, KernelSchedWatch *watch, _Atomic uint32_t *word, uint32_t seen,
                            void (*fire)(KernelSchedWatch *watch));
void kernel_sched_watch_cancel(KernelSched *sched, KernelSchedWatch *watch);

// A snapshot's freeze of `process`, whose threads this scheduler runs (refactor/35-exec-phases.md
// section 5): marks the process freezing and returns. The scheduler then runs only threads that
// have not stopped yet (a parked call ends with EINTR and is restarted, as for a signal), and once
// each is held at a safe point or ending, calls frozen(context, process) between two slices, with
// every thread's registers in its task->regs. frozen takes the snapshot and may thaw the process
// (kernel_signal_thaw) or end it.
void kernel_sched_freeze(KernelSched *sched, struct KernelProcess *process,
                         void (*frozen)(void *context, struct KernelProcess *process), void *context);

#endif
