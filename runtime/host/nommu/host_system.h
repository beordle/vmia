#ifndef ELF_RUNTIME_HOST_WASM_HOST_SYSTEM_H
#define ELF_RUNTIME_HOST_WASM_HOST_SYSTEM_H

// The WebAssembly host's primitives for core/ (core/host.h): one wasm thread runs every guest
// thread on core's M:1 scheduler (core/sched/sched.h), so nothing waits in place, a thread is
// interrupted by asking it to stop at a safe point, and its CPU time is what its slices took (KernelSchedThread.cpu_ns). What
// a process's end means for the instance is the worker's (WasmHostWorker).

#include "core/host.h"
#include "core/instance/process_table.h"

#include <stdatomic.h>
#include <stdint.h>

// What the host keeps of a guest thread; the worker has one in each of its threads.
typedef struct {
    _Atomic int kicked; // HostThread.interrupt: the thread stops at a safe point before it runs on
} WasmHostThread;

typedef struct {
    // The record of the thread that runs `task`.
    WasmHostThread *(*thread_of)(struct KernelTask *task);
    // HostProc.default_action and HostProc.end_alone, for the worker's processes.
    void (*default_action)(int signal);
    int (*end_alone)(struct KernelProcess *process, int signal);
} WasmHostWorker;

// The Host every guest process of the worker has (KernelProcess.host), with `worker`'s calls and
// the worker's memory and tasks (`mem`, `task`).
const Host *wasm_host_system(const WasmHostWorker *worker, const HostMem *mem, const HostTask *task);

// Whether the thread was interrupted since it was last asked, which it is no longer then.
int wasm_host_kicked(WasmHostThread *thread);
// Whether it was, which stays for who acts on it.
static inline int wasm_host_kick_waits(WasmHostThread *thread) {
    return atomic_load_explicit(&thread->kicked, memory_order_relaxed) != 0;
}

// The process table's host part (KernelProcessTable.host): one host process, always there. Its context
// is the worker's KernelProcessSet (core/task/process_set.h): a thread that waits in place, as one that
// asks another process does (core/task/remote.h), answers for the processes itself first, so that all
// workers may wait at once with nobody left to run the relay.
extern const KernelProcessTableHost wasm_process_table_host;

#endif
