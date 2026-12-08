#ifndef ELF_RUNTIME_CORE_HOST_H
#define ELF_RUNTIME_CORE_HOST_H

// What core/ asks of the host system (refactor/ARCHITECTURE.md, "host"): tables of primitives,
// one per domain, hung off KernelProcess.host. Members join as the system calls that need them
// move into core/; a host leaves out what it cannot do, and core/ then answers as Linux does
// without it (usually ENOSYS).

#include <stdint.h>

#include "abi_wire.h"

struct KernelProcess;
struct KernelTask;
struct GuestFdResource;
struct KernelHandoff;
struct KernelExecStart;

typedef struct HostThread {
    // Sleeps until process->signal_events is no longer `seen` (a signal was posted to the
    // process or one of its threads: kernel_signal_post), or until *timeout_ns nanoseconds pass
    // (NULL: no limit), taking the time slept off *timeout_ns. Releases what the host holds while
    // a system call runs. 0, or -ETIMEDOUT.
    int (*wait_signal)(struct KernelProcess *process, uint32_t seen, int64_t *timeout_ns);
    // process->signal_events changed: wake the threads waiting for it. Async-signal-safe.
    void (*signal_posted)(struct KernelProcess *process);
    // Brings `task`, a thread of this process, to a safe point soon: a host call it waits in fails
    // with EINTR, and guest code it runs stops where the engine can deliver signals
    // (kernel_signal_deliver). Returns at once. Async-signal-safe. Optional: without it, a thread
    // takes its signals when its current system call ends.
    void (*interrupt)(struct KernelTask *task);
    // Optional. Makes the host system call `number` (the host's own numbering) with `args` for
    // `task`, the calling thread, so that an interrupt (above) ends it with EINTR wherever it
    // comes: while it sleeps, or before it has begun to. Returns what the call returns, a
    // negative host errno for a failure. Without it, a host call that may sleep for long (a read
    // of a pipe) is made as it is, and an interrupt that comes just before it starts to sleep is
    // not seen until it returns by itself.
    long (*host_call)(struct KernelTask *task, long number, const uint64_t args[6]);
    // Optional. Runs run(argument) on a new host thread of this process, which takes no guest
    // signal and runs no guest code, and ends as run returns: a thread of the kernel's own (the
    // process's timers, core/task/timer.h). 0, or a negative Linux errno. Without it, what needs
    // such a thread is ENOSYS.
    int (*start)(void (*run)(void *argument), void *argument);
    // Optional. `task`'s name changed to `name` (KernelTask.comm, at most 15 bytes and a NUL), on
    // the host thread that runs it: the host names the calling thread so, so that the host's own
    // tools (top, ps, a debugger, a profiler) show the guest's threads by their names.
    void (*named)(struct KernelTask *task, const char *name);
    // Optional. The CPU time the host thread that runs `task` has used since it began, in user
    // and in system mode: of the calling thread or of another of this host process's guest
    // threads (Linux: the thread's CPU clocks; macOS: thread_info; Windows: GetThreadTimes). A
    // task that has no host thread yet has used none. 0, or a negative Linux errno. Core sums a
    // process's CPU time from it (core/task/clock.h, kernel_process_cpu); without it, the host's
    // count of its whole process is the guest process's.
    int (*cpu_time)(struct KernelTask *task, uint64_t *user_ns, uint64_t *system_ns);
} HostThread;

typedef enum {
    HOST_SIGNAL_CATCH,  // caught and posted (kernel_signal_post), which decides what it does
    HOST_SIGNAL_IGNORE, // the guest ignores it: the host may drop it (and reap children itself)
} HostSignalRoute;

// Who a signal goes to: a process (kill, rt_sigqueueinfo: the target is a pid, 0 for the sender's
// process group, -1 for every process it may signal, or a negated process group) or a thread
// (tkill, tgkill, rt_tgsigqueueinfo: the target is a tid, in thread group `group` unless that is
// 0). A thread that runs a vfork child keeps a signal for itself as its own process's thread until
// it is back (core/task/vfork.h, kernel_vfork_thread_pending).
typedef enum { HOST_SIGNAL_PROCESS, HOST_SIGNAL_THREAD } HostSignalTarget;

typedef struct HostProc {
    // What becomes of signal `signal` when the host delivers it to this process, from another
    // process or the process itself: it follows the guest's disposition. Optional: a host that
    // leaves it out catches every signal.
    void (*route_signal)(int signal, HostSignalRoute route);
    // Sends `info` (whose ssi_signo is 1..64, or 0 to check that the receiver exists and may be
    // signalled) from `sender` to `target`. With a process table (core/instance/process_table.h), `target`
    // and `group` are host identities the table resolved the guest's ids to: a host process, or a
    // host thread of host process `group`; without one, the guest's arguments as they are. Signals
    // for the sender's own process go to kernel_signal_post, the receiving thread's task with
    // them. 0 or -errno.
    int64_t (*send_signal)(struct KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info);
    // Optional for a host that resolves guest IDs itself. Only guest signal syscalls call this;
    // kernel-generated events still deliver to their already resolved recipients.
    int64_t (*send_guest_signal)(struct KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                                 const LinuxSignalfdSiginfo *info);
    // Carries out the default action of `signal` on this process: ends it as killed by the
    // signal (with a core dump where that is the action), or stops it until it is continued, and
    // then returns. Never a stop signal on a host with `job_stopped`.
    void (*default_action)(int signal);
    // Optional, for a host process that runs several guest processes (refactor/22-single-process.md,
    // section 15): the default action of `signal` ends `process`, and the host ends that guest
    // process alone (kernel_process_end_request) rather than itself: 1. 0 leaves it to
    // default_action (the host process's own guest process, whose end is the host process's).
    // Async-signal-safe: it may run in a host signal handler.
    int (*end_alone)(struct KernelProcess *process, int signal);
    // Optional. A host that has it leaves stops to the kernel (core/task/sys_signal.c, "Stops"): the
    // process's threads park at their safe points, holding no lock, until SIGCONT, and no host
    // stop ever lands on a worker inside a critical section. The kernel calls it as `process`
    // stops by `signal`, and with 0 as it is continued, for the host's own job control; it returns
    // at once. Such a host must never stop a worker for the guest: a guest's SIGSTOP crosses
    // workers through the process table (kernel_process_signal), and SIGCONT is caught whatever
    // the guest's disposition (HostProc.route_signal is told to catch it).
    void (*job_stopped)(struct KernelProcess *process, int signal);
    // Optional for hosts that keep process state without the instance process table.
    int (*dumpable)(struct KernelTask *task, int set);
    // Optional. Starts a clean worker of the instance, one that has run no guest code, as guest
    // process `pid`, which the vfork child `task` runs is: it runs the program of exec record
    // `record` (core/task/exec_record.h), with the record's handles. Called with the locks of
    // KSYS_LOCK_ALL held. Returns the new worker's host identity, which the process table has for
    // `pid` by then, or a negative errno.
    // A host that cannot start one at once (a new wasm memory, a module to instantiate) may answer
    // -LINUX_EINPROGRESS when `start` is not NULL: it goes on with `record` and the handoff host
    // it names, which stay as they are, and reports the end with kernel_exec_started(start, ...);
    // the execve parks meanwhile, and the host calls kernel_exec_record_pending first as it runs
    // the call again (refactor/35-exec-phases.md, vfork children). A host that always answers at
    // once ignores `start`.
    int64_t (*start_exec)(struct KernelTask *task, int32_t pid, const struct KernelHandoff *record,
                          struct KernelExecStart *start);
} HostProc;

// Signal-driven I/O (core/fd/fasync.h).
typedef struct HostAsync {
    // Watches the host object of `resource` for `process`: while `async`, the host tells the
    // kernel each change of its readiness (kernel_fasync_ready); either way, out-of-band data on a
    // socket (kernel_fasync_urgent). Called as an open file gets an owner or O_ASYNC is set or
    // cleared on it. 0, or a negative Linux errno (-ENOTSUP for a file it cannot watch).
    int (*watch)(struct KernelProcess *process, const struct GuestFdResource *resource, int async);
} HostAsync;

typedef struct Host {
    const HostThread *thread;
    const HostProc *proc;
    const HostAsync *async; // optional
} Host;

#endif
