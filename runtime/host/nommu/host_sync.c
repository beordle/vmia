// Locks and clocks of the WebAssembly host (core/host_sync.h, host_sync_host.h).
//
// Under M:1 no thread sleeps in the host: a system call that has to wait stops and is made again
// later ("park and redo", refactor/34-wasm.md section 7). Until core/ is converted, any wait that
// reaches a condition variable here stops the instance with the reason, never returns early.

#include "host_sync_host.h"

#include "core/host_sync.h"
#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

_Noreturn void host_wasm_sync_broken(const char *what) {
    fprintf(stderr, "vmia: %s (wasm host, M:1)\n", what);
    abort();
}

void kernel_mutex_init_fair(KernelMutex *m) { kernel_mutex_init(m); }
void kernel_cond_init(KernelCond *c) { (void)c; }
void kernel_cond_destroy(KernelCond *c) { (void)c; }

int kernel_cond_wait(KernelCond *c, KernelMutex *m) {
    (void)c, (void)m;
    host_wasm_sync_broken("a wait on a condition variable, not yet park-and-redo");
}

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    (void)c, (void)m;
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    host_wasm_sync_broken("a timed wait on a condition variable, not yet park-and-redo");
}

int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, struct KernelTask *task, int64_t timeout_ns) {
    (void)c, (void)m, (void)task;
    if (timeout_ns == 0) return -LINUX_ETIMEDOUT;
    host_wasm_sync_broken("a guest wait on a condition variable, not yet park-and-redo");
}

static int64_t clock_ns(clockid_t id) {
    struct timespec t;
    if (clock_gettime(id, &t)) return 0;
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int64_t host_clock_monotonic_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
int64_t host_clock_coarse_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
int64_t host_clock_realtime_ns(void) { return clock_ns(CLOCK_REALTIME); }

// One wasm thread runs every guest thread, so the host knows only the instance's CPU time; a guest
// thread's own share is the M:1 execution context's to count (34-wasm.md section 6).
// Standard C's clock(); wasi-libc keeps it behind _WASI_EMULATED_PROCESS_CLOCKS (build_wasm.sh).
int64_t host_thread_cpu_ns(void) {
    clock_t used = clock();
    return used == (clock_t)-1 ? 0 : (int64_t)((double)used * 1e9 / CLOCKS_PER_SEC);
}

// One wasm thread runs the whole instance (M:1): one CPU.
int host_online_cpus(void) { return 1; }

// Linux clock `clock`, from the host's (core/task/clock.h): realtime, the monotonic ones and
// boottime; the CPU clocks are core's (kernel_cpu_clock).
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    int64_t ns;
    switch (clock) {
    case 0: case 5: // REALTIME, REALTIME_COARSE
        ns = host_clock_realtime_ns();
        break;
    case 1: case 4: case 6: case 7: // MONOTONIC, _RAW, _COARSE, BOOTTIME
        ns = host_clock_monotonic_ns();
        break;
    default: return -LINUX_EINVAL;
    }
    if (resolution) ns = 1000; // performance.now()'s, at its finest
    value[0] = ns / 1000000000;
    value[1] = ns % 1000000000;
    return 0;
}

// The embedder's random bytes (WASI random_get: crypto.getRandomValues), 256 at a time as
// getentropy takes them.
int host_random_bytes(void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        size_t part = size - done < 256 ? size - done : 256;
        if (getentropy((unsigned char *)buffer + done, part)) return -LINUX_EIO;
        done += part;
    }
    return 0;
}

// One wasm thread runs every guest thread: the scheduler, not the host, gives the others a turn.
void host_thread_yield(void) {}

// No pages fault in a wasm memory.
void host_thread_faults(uint64_t *minor, uint64_t *major) { *minor = 0, *major = 0; }
