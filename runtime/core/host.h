#ifndef ELF_RUNTIME_CORE_HOST_H
#define ELF_RUNTIME_CORE_HOST_H

// What core/ asks of the host system (refactor/ARCHITECTURE.md, "host"): tables of primitives,
// one per domain, hung off KernelProcess.host. The worker assembles its Host from its host's
// tables (host/<os>/) and its own (mem, task). Members join as the system calls that need them
// move into core/; a host leaves out what it cannot do, and core/ then answers as Linux does
// without it (usually ENOSYS).

#include <stdint.h>

#include "abi_wire.h"
#include "types.h"

struct KernelProcess;
struct KernelTask;
struct GuestFdResource;
struct KernelHandoff;
struct KernelRusage;
struct GuestFdEventOps;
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
    // Optional. Sleeps the calling thread, which runs `task`, until the guest's monotonic clock
    // (kernel_clock_monotonic_ns) reads `deadline_ns`, as precisely as the host's best timer can:
    // 0 then (or a little before; the kernel looks at its clock again), or -EINTR as soon as an
    // interrupt (above) comes for `task`, also one that came before it began to sleep. Called with
    // no lock of the process held (kernel_block_begin). The kernel's sleeps (nanosleep,
    // clock_nanosleep: core/task/clock.h) use it; without it, they wait on a blocker, as precise as
    // the host's condition variables.
    int (*sleep_until)(struct KernelTask *task, int64_t deadline_ns);
    // Optional. The calling thread, which runs `task`, woke from a wait of the kernel's and the
    // kernel looks again at what an interrupt (above) can be for, as Linux's recalc_sigpending
    // takes TIF_SIGPENDING off when no signal is left for the thread: an interrupt that came
    // before this call is answered, and the next host call the thread makes may sleep. One that
    // comes after it ends that call as any does. A host whose interrupt is not remembered past
    // the wait it ends needs none.
    void (*interrupt_seen)(struct KernelTask *task);
    // Optional, both or neither: what membarrier is made of (core/task/membarrier.h). `barriers`
    // says whose threads the host can reach for `task` (HOST_BARRIER_*, or-ed; 0: nobody's), and
    // `barrier` makes each of them that runs now execute a full memory barrier before it returns:
    // 0, a negative Linux errno, or KERNEL_PARK where the thread waits by its scheduler for the
    // others (the call is then made again, core/event/park.h).
    unsigned (*barriers)(struct KernelTask *task);
    int64_t (*barrier)(struct KernelTask *task, unsigned whose);
} HostThread;

enum {
    HOST_BARRIER_PROCESS = 1,  // the threads of the task's process
    HOST_BARRIER_INSTANCE = 2, // every guest process's
};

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

// The address space's mappings, which the worker keeps with the execution backend's view of them
// (KernelProcess.memory): mmap(2) and its kin, with Linux's arguments, for `task` of the process.
// Each returns what the system call returns, or a negative Linux errno. Called with the locks of
// the call's class held (core/syscall_table.h). A member left out makes its calls ENOSYS.
typedef struct HostMem {
    int64_t (*map)(struct KernelTask *task, const uint64_t args[6]);
    int64_t (*unmap)(struct KernelTask *task, uint64_t address, uint64_t size);
    // For a debugger's store into code too (core/task/remote.c): then `task` may be a stand-in of
    // the process that has nothing but `process`, and the worker reads nothing else of it.
    int64_t (*protect)(struct KernelTask *task, uint64_t address, uint64_t size, uint64_t prot);
    int64_t (*remap)(struct KernelTask *task, const uint64_t args[6]);
    int64_t (*advise)(struct KernelTask *task, uint64_t address, uint64_t size, uint64_t advice);
    int64_t (*mincore)(struct KernelTask *task, uint64_t address, uint64_t size, uint64_t vector);
    int64_t (*sync)(struct KernelTask *task, uint64_t address, uint64_t size, uint64_t flags);
    // The program break (brk(2)): the new one, or the old one when `address` cannot be it.
    uint64_t (*brk)(struct KernelTask *task, uint64_t address);
    // Maps open file `file` as mmap(2) (`args`, whose descriptor is unused) maps a descriptor's:
    // what shmat does with a System V segment's file (core/ipc/sysvipc.h). Called with the address
    // space locked for writing.
    int64_t (*map_file)(struct KernelTask *task, const struct GuestFdResource *file, const uint64_t args[6]);
    // Whether x86-64's mmap with MAP_FIXED_NOREPLACE at `args` would land on a mapping the host
    // keeps that the guest's regions do not show. Called with the address space read-locked.
    int (*noreplace_collision)(struct KernelTask *task, const uint64_t args[6]);
    // memfd_create(2) where the instance keeps no tmpfs of its own (core/fs/tmpfs.h).
    int64_t (*memfd_create)(struct KernelTask *task, uint64_t name, uint64_t flags);
} HostMem;

// What makes and changes the worker's guest tasks: their host threads and processes, the
// engine's registers that a GuestContext does not hold, and what the host keeps per thread. With
// Linux's arguments, for `task`, the calling thread; each returns what the system call returns, or
// a negative Linux errno. A member left out makes its calls ENOSYS.
typedef struct HostTask {
    // A new thread (KernelCloneArgs in `args`, core/task/sys_task.h) or process: core/ checks the
    // request, writes the tids and keeps the process table (kernel_clone_task).
    int64_t (*clone_thread)(struct KernelTask *task, const uint64_t args[6]);
    int64_t (*fork)(struct KernelTask *task, const uint64_t args[6]);
    // Around a fork that copies the address space (a new process without CLONE_VM), from before
    // core/ checks it to after `fork` returned: for a worker whose translations of guest addresses
    // outlive a change of the tables they came from (vmia-mt.wasm, refactor/34-wasm.md section
    // 4.0.1). fork_quiesce keeps the process's other threads out of guest code until fork_resume,
    // which makes every thread drop the translations it took before, before it runs again. Called
    // in the system call, with its locks held; it may let go of them while it waits
    // (kernel_block_begin). fork_resume follows only a fork_quiesce that returned nonzero.
    // Optional, both or neither.
    int (*fork_quiesce)(struct KernelTask *task);
    void (*fork_resume)(struct KernelTask *task);
    int64_t (*execve)(struct KernelTask *task, const uint64_t args[6]);
    // futex(2), but for the PI commands where core/ keeps the futex words (core/event/futex.h).
    int64_t (*futex)(struct KernelTask *task, const uint64_t args[6]);
    // Sleeps while the word at `address` holds `expected`, on the key FUTEX_PRIVATE_FLAG names, so
    // that a private FUTEX_WAKE ends it, until `deadline` (NULL: none), an absolute time of the
    // guest's CLOCK_MONOTONIC. For waits that are not a guest's futex(2) (Darwin's ulock): their
    // deadline is not in guest memory. 0, -LINUX_EAGAIN (the word holds something else),
    // -LINUX_ETIMEDOUT, -LINUX_EINTR, or the word's error. Lets go of what the call holds.
    int64_t (*futex_wait_until)(struct KernelTask *task, uint64_t address, uint32_t expected,
                                const KernelTimespec *deadline);
    // set_tid_address(2)'s word, which the worker clears and wakes as the thread ends; core/
    // answers the tid.
    int64_t (*set_tid_address)(struct KernelTask *task, uint64_t address);
    // arch_prctl(2), x86-64's.
    int64_t (*arch_prctl)(struct KernelTask *task, uint64_t code, uint64_t address);
    // The thread pointer registers of `task` that a GuestContext does not hold: x86-64's FS and GS
    // bases; TPIDR_EL0 (and 0); of an AArch32 program TPIDRRO_EL0 (and 0), its TPIDRURO (mrc p15, 0,
    // Rt, c13, c0, 3). Read into `bases`, or set from them (core/task/ptrace.c, and AArch32's
    // set_tls: core/syscall_aarch32.c).
    void (*thread_bases)(struct KernelTask *task, int set, uint64_t bases[2]);
    // IA-32's set_thread_area (`set`) and get_thread_area on the calling thread's TLS entries, the
    // descriptor copied in by core/ (core/syscall_ia32.c). Returns what the call returns. Optional.
    int64_t (*tls_area)(struct KernelTask *task, int set, LinuxUserDesc *desc);
    // The calling process's local descriptor table (modify_ldt; core/syscall.c checks the call and
    // copies guest memory): read up to `size` bytes of its descriptors into `bytes` and return how
    // many it has (`desc` NULL), or write `desc`, in the old mode (`old_mode`) or the new. Optional:
    // without it modify_ldt is ENOSYS.
    int64_t (*modify_ldt)(struct KernelTask *task, const LinuxUserDesc *desc, int old_mode, void *bytes, size_t size);
    // prlimit64(2) of the calling process (pid 0 or its own), for a worker that keeps limits of
    // its own; without it core/ answers as Linux's defaults.
    int64_t (*prlimit)(struct KernelTask *task, const uint64_t args[6]);
    // The host's resource usage (KernelHostUsage, core/task/clock.h): what getrusage(2) and
    // times(2) report. Without it they fail with ENOSYS.
    int (*usage)(struct KernelTask *task, int who, struct KernelRusage *out);
    // Test-only (core/guest.h, GUEST_TEST_IOCTL_*): args[0] GUEST_TEST_HOST_HANDLE answers the host
    // handle of descriptor args[1]; GUEST_TEST_IMPORT imports host handle args[3] of guest process
    // args[2] (Instance.import_handle) as a new descriptor. A worker that does not enable it leaves
    // it out or answers -ENOSYS, and the ioctl goes to the file as any other.
    int64_t (*test_handle)(struct KernelTask *task, const uint64_t args[6]);
    // This worker can run a synchronous child sharing its filesystem context (CLONE_VFORK with
    // CLONE_VM, CLONE_FS: core/task/vfork.h).
    int clone_fs_vfork;
} HostTask;

typedef struct Host {
    const HostThread *thread;
    const HostProc *proc;
    const HostAsync *async;           // optional
    const HostMem *mem;               // the worker's
    const HostTask *task;             // the worker's
    // poll, select, epoll, eventfd and inotify over the process's descriptors (core/fd/fd_events.h).
    // Each member optional: a NULL one makes its calls ENOSYS.
    const struct GuestFdEventOps *events;
} Host;

#endif
