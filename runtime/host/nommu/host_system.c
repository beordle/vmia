// The WebAssembly host's primitives for core/ (host/wasm/host_system.h).

#include "host/nommu/host_system.h"
#include "core/sched/sched.h"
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

static const HostThread host_thread = {
    .wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = interrupt_task, .cpu_time = cpu_time,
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
