#ifndef ELF_RUNTIME_CORE_HOST_H
#define ELF_RUNTIME_CORE_HOST_H

// What core/ asks of the host system (refactor/ARCHITECTURE.md, "host"): tables of primitives,
// one per domain, hung off KernelProcess.host. Members join as the system calls that need them
// move into core/; a host leaves out what it cannot do, and core/ then answers as Linux does
// without it (usually ENOSYS).

#include <stdint.h>

struct KernelProcess;

typedef struct HostThread {
    // Sleeps until process->signal_events is no longer `seen` (a signal was posted to the
    // process or one of its threads: kernel_signal_post), or until `timeout_ns` passes (negative:
    // no limit). Releases what the host holds while a system call runs. 0, or -ETIMEDOUT.
    int (*wait_signal)(struct KernelProcess *process, uint32_t seen, int64_t timeout_ns);
    // process->signal_events changed: wake the threads waiting for it. Async-signal-safe.
    void (*signal_posted)(struct KernelProcess *process);
} HostThread;

typedef enum {
    HOST_SIGNAL_DEFAULT, // the host's default action, which is Linux's
    HOST_SIGNAL_IGNORE,
    HOST_SIGNAL_CATCH,   // caught and posted to the receiving thread's task (kernel_signal_post)
} HostSignalRoute;

typedef struct HostProc {
    // What becomes of signal `signal` when the host delivers it to this process, from another
    // process or the process itself: it follows the guest's disposition.
    void (*route_signal)(int signal, HostSignalRoute route);
    // Carries out the default action of `signal` on this process: ends it as killed by the
    // signal (with a core dump where that is the action), or stops it until it is continued, and
    // then returns.
    void (*default_action)(int signal);
} HostProc;

typedef struct Host {
    const HostThread *thread;
    const HostProc *proc;
} Host;

#endif
