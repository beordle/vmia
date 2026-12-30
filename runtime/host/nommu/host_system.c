// The WebAssembly host's primitives for core/ (host/wasm/host_system.h).

#include "host/nommu/host_system.h"
#include "core/event/kernel_lock.h"
#include "core/sched/sched.h"
#include "core/task/process_set.h"
#include "core/task/task.h"
#include "host/nommu/events.h"

#include <stdio.h>
#include <stdlib.h>

static const WasmHostWorker *worker;

// M:1 waits only in the scheduler: a wait in place is a bug of core's, and says so.
static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    (void)process, (void)seen, (void)timeout_ns;
    fprintf(stderr, "vmia: a thread waited in place (HostThread.wait_signal), which M:1 cannot\n");
    abort();
}

// A posted signal is seen at the thread's next safe point, which the scheduler reaches.
static void signal_posted(KernelProcess *process) { (void)process; }

static void interrupt_task(KernelTask *task) { atomic_store(&worker->thread_of(task)->kicked, 1); }

static int cpu_time(KernelTask *task, uint64_t *user_ns, uint64_t *system_ns) {
    *user_ns = task->sched ? task->sched->cpu_ns : 0;
    *system_ns = 0;
    return 0;
}

static unsigned barriers(KernelTask *task) { return task->sched ? HOST_BARRIER_PROCESS | HOST_BARRIER_INSTANCE : 0; }

static int64_t barrier(KernelTask *task, unsigned whose) {
    return kernel_sched_barrier(task, whose == HOST_BARRIER_INSTANCE);
}

static const HostThread host_thread = {
    .wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = interrupt_task, .cpu_time = cpu_time,
    .barriers = barriers, .barrier = barrier,
};

static void default_action(int signal) { worker->default_action(signal); }

static int end_alone(KernelProcess *process, int signal) { return worker->end_alone(process, signal); }

static const HostProc host_proc = {.default_action = default_action, .end_alone = end_alone};

static Host host_system = {.thread = &host_thread, .proc = &host_proc, .events = &wasm_fd_events};

const Host *wasm_host_system(const WasmHostWorker *calls, const HostMem *mem, const HostTask *task) {
    worker = calls;
    host_system.mem = mem;
    host_system.task = task;
    return &host_system;
}

int wasm_host_kicked(WasmHostThread *thread) { return atomic_exchange(&thread->kicked, 0); }

// ---- The process table --------------------------------------------------------------------------

static void table_yield(void) {}

static int table_alive(void *context, int64_t host) {
    (void)context, (void)host;
    return 1;
}

// In place, on a worker of several (vmia-mt.wasm). The answer may need the locks of the caller's own
// process, which its other threads wait for behind this one: they are let go of, as the contract says.
static int table_wait(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
#ifdef __wasm_atomics__
    enum { LOOK_AGAIN_NS = 5000000 }; // what else moves without a notice: a signal, a tracee that runs
    (void)task;
    KernelTask *caller = kernel_current;
    kernel_block_begin(caller);
    kernel_current = NULL; // the relay is no task's
    kernel_process_set_relay(context);
    kernel_current = caller;
    __builtin_wasm_memory_atomic_wait32((int *)events, (int)seen, LOOK_AGAIN_NS);
    kernel_block_end(caller);
    return 0;
#else
    (void)context, (void)task, (void)events, (void)seen;
    fprintf(stderr, "vmia: a thread waited in place on the process table, which M:1 cannot\n");
    abort();
#endif
}

static void table_notify(void *context, const KernelPidNotice *notice) {
    (void)context;
#ifdef __wasm_atomics__
    if (notice->events) __builtin_wasm_memory_atomic_notify((int *)notice->events, UINT32_MAX);
#else
    (void)notice; // a parked call looks at the word itself
#endif
}

const KernelProcessTableHost wasm_process_table_host = {
    .yield = table_yield, .alive = table_alive, .wait = table_wait, .notify = table_notify,
};
