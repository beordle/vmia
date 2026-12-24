#ifndef ELF_RUNTIME_CORE_TASK_H
#define ELF_RUNTIME_CORE_TASK_H

// The kernel's process and thread objects (refactor/02-context.md). Every system call runs for
// one KernelTask, and through it for its KernelProcess: the state Linux keeps per thread and per
// process lives here, in core/, not in each worker. Members join as their system calls move into
// core/.
//
// Workers embed a KernelTask in their own thread object, which finds its way back from it, and
// keep one KernelProcess per guest process; a fork child has the copies the host's fork made.

#include "abi/guest_abi.h"
#include "abi/signal_layout.h"
#include "core/task/cred.h"
#include "core/instance/record.h"
#include "core/task/darwin_syscall.h"
#include "core/guest.h"
#include "core/host.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/files.h"
#include "core/perf/perf.h"
#include "core/task/signal.h"
#include "core/task/clock.h"

struct Instance;
struct KernelStopWait;
struct KernelThreadBlocker;
struct KernelSignalDispositions;

// KernelProcess.compat: the 32-bit ABIs a worker runs beside its own.
enum { KERNEL_COMPAT_I386 = 1u << 0, KERNEL_COMPAT_AARCH32 = 1u << 1 };

// The bit of KernelProcess.compat that `machine` needs, or 0 for a machine that is not a 32-bit one.
static inline unsigned kernel_compat_bit(GuestMachine machine) {
    return machine == GUEST_I386 ? KERNEL_COMPAT_I386 : machine == GUEST_AARCH32 ? KERNEL_COMPAT_AARCH32 : 0;
}

typedef struct KernelProcess {
    GuestMachine machine;
    uint8_t dual_isa; // 1 when the worker can execute both GUEST_X86_64 and GUEST_AARCH64 ELFs
    // The 32-bit ABIs the worker runs beside its own (KERNEL_COMPAT_*): IA-32 programs on its x86-64
    // CPU, as Linux's IA32_EMULATION (refactor/57-ia32.md), AArch32 ones in an AArch64 process, as
    // arm64's CONFIG_COMPAT (refactor/58-aarch32.md). A file of such a machine is prepared as that
    // machine (kernel_program_machine).
    uint8_t compat;
    // The guest's pid: what getpid returns, and the sender of the signals it sends. It comes from
    // the instance's process table (core/task/sys_process.h).
    int32_t pid;
    // The guest architecture's ABI (abi/guest_abi.h) and the host's primitives (core/host.h).
    // Without them, core/ leaves what needs them to the worker's operations: signal delivery,
    // rt_sigreturn, sigaltstack, sigsuspend, pause and rt_sigpending.
    const struct GuestAbi *abi;
    // While it runs a Darwin program, `abi` is darwin_abi: the architecture's Linux one, kept in
    // linux_abi, with Darwin's signal frame (kernel_darwin_activate_process).
    GuestAbi darwin_abi;
    const GuestAbi *linux_abi;
    const Host *host;
    // Its files: the descriptor table (files->table), the mount table, working directory and umask
    // over it (core/fd/files.h), and its sockets over them (core/net/socket.h). A vfork child has
    // its own (core/task/vfork.h). The worker keeps them; NULL files make the file calls ENOSYS.
    struct KernelFiles *files;
    const struct GuestSockets *sockets;
    // The instance whose process table has the process, and whose objects it shares.
    struct Instance *instance;
    // The address space as the kernel sees it. The host owns the mappings behind it and changes
    // both together (HostMem; host/linux/memory.h, host/win32/memory.c, macOS's execution memory).
    GuestMemory *memory;
    // Mach names belong to the process. Exec installs a fresh namespace for the new image.
    // It makes a KernelProcess over a megabyte (1.6 MB on x86-64), more than a thread's dispatch
    // stack holds (1 MB in the Linux worker): a KernelProcess is set field by field where it lies
    // (in calloc's zeros), never built as a value, a compound literal or a return, which is a
    // temporary on the stack. A fork in a window makes the child's on a guest thread's stack.
    DarwinAbiState darwin;
    DarwinAuditInfo darwin_audit; // the guest audit session survives exec
    uint32_t darwin_task_qos[2]; // base latency and throughput policies of the task
    int32_t darwin_iopolicy_types[16]; // per-thread iopolicysys values (e.g. IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES)
    // Where the waiters of its futex words sleep for the futexes whose words hold tids, PI
    // futexes and robust lists, which core/ keeps in the process table's tids (core/task/sys_process.h,
    // core/event/futex.h): the process's own futex table, or the host's futexes (Linux). NULL, or no
    // process table, leaves them to the worker's operations.
    struct KernelFutexWords *futex_words;
    // The private dispositions, or the handler cache for asynchronous posting while the
    // complete dispositions are in a table shared by CLONE_SIGHAND.
    LinuxSigAction actions[64];
    struct KernelSignalDispositions *shared_dispositions;
    struct KernelProcess *disposition_next;
    uint64_t vdso_sigreturn; // where handlers without SA_RESTORER return: the vDSO's trampoline, or 0
    // An IA-32 program's handler without SA_SIGINFO, whose frame is the old one, returns to the
    // vDSO's __kernel_sigreturn instead (refactor/57-ia32.md); 0 for the others.
    uint64_t vdso_sigreturn_legacy;
    // What its signal frames hold, from the CPU it is shown (kernel_signal_set_cpu; unset, the
    // default model's: guest_cpu_model_default).
    GuestSignalLayout signal_layout;
    // Pending signals and the wake counter belong to this process even if it shares dispositions.
    KernelSignalQueue shared_pending;
    _Atomic uint32_t signal_events;
    // The signalfds that read its signals (core/task/signalfd.h: those it made, read or polled),
    // under their own lock.
    struct KernelSignalfdWatch *signalfds;
    // A vfork child (core/task/vfork.h): what its thread was as the parent, with the parent's process
    // (kernel_vfork_start). NULL otherwise.
    struct KernelVfork *vfork;
    // How many of its threads run a vfork child of their own now (kernel_vfork_start): an execve
    // of another thread, or a snapshot's freeze, waits for them to be back (they share memory).
    // Under the locks of the SIGNAL class.
    unsigned vfork_children;
    // Those children, through vfork_next: processes this host process runs as well, which the
    // signals queued for them reach here (kernel_signal_receive). Under the same locks.
    struct KernelProcess *vfork_first, *vfork_next;
    // Signals the host's controlling terminal sent, by bit (kernel_signal_from_terminal), and the
    // terminal's id, which the relay takes over.
    _Atomic uint64_t terminal_signals;
    _Atomic uint32_t terminal;
    // Dumpability for workers without a shared process-table record.
    int nondumpable;
    // A vfork child's process runs in its parent's memory, under its parent's locks: these, which
    // kernel_lock_acquire takes in place of `locks`. NULL otherwise.
    struct KernelLocks *shared_locks;
    // Its threads, linked through KernelTask.next_task, as far as the host lists them
    // (kernel_task_link): the threads a process-directed signal is passed on to and the ones
    // execve ends. Under the locks of the SIGNAL class (core/event/kernel_lock.h: `big`, or `files` in
    // fine mode).
    struct KernelTask *tasks;
    // While threads wait for the others to stop (kernel_signal_stop_others: execve, a snapshot's
    // freeze), the innermost of their waits, each linked to the one it began within: all are
    // woken as a thread leaves the list or parks. Under the same locks.
    struct KernelStopWait *stop_waiter;
    // Set when a process-directed signal arrived at a thread that blocks it: the next thread that
    // delivers signals passes it on to one that does not (kernel_signal_post).
    _Atomic uint32_t forward_signals;
    // KERNEL_EXIT_SIGNAL for whichever thread returns next (core/task/observe.h): a signal for the
    // process came with no thread chosen to take it.
    _Atomic uint32_t exit_work;
    // The signals the guest ignores, and those of them the host catches all the same since a
    // thread blocks them (core/task/sys_signal.c, "What the host catches"); a spin lock orders what
    // the host is told (HostProc.route_signal).
    _Atomic uint64_t ignored;
    _Atomic uint64_t ignored_caught;
    _Atomic uint32_t routes_lock;
    // Set while the host stops every thread for a snapshot (KERNEL_STOP_PARK, kernel_signal_thaw).
    _Atomic uint32_t freezing;
    // Job control, on a host that leaves stops to the kernel (HostProc.job_stopped;
    // core/task/sys_signal.c, "Stops"): the signal the process is stopped by (0 while it runs), set
    // when a stop is continued until the continue is reported, the SIGCONTs it got so far, and
    // that count when each stop signal (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU) was last sent; the
    // stop signals it got so far, and that count when a SIGCONT was last sent.
    _Atomic uint32_t job_stop;
    _Atomic uint32_t job_continued;
    // The stop signal reported to the process table and the host, once every thread parked (0
    // while none is): what a continue reports the end of.
    _Atomic uint32_t stop_reported;
    _Atomic uint32_t continues;
    _Atomic uint32_t stop_sent[4];
    _Atomic uint32_t stops;
    _Atomic uint32_t continue_sent;
    // The locks its system calls take (core/event/kernel_lock.h), kernel_locks_init before any of
    // its threads runs.
    KernelLocks locks;
    // Its timers (core/task/timer.h): ITIMER_REAL and the POSIX timers, from their first use.
    struct KernelTimers *timers;
    // The scheduler that runs its threads, all on one host thread (M:1, core/sched/sched.h), whose
    // time queue then drives its timers; NULL where each thread has a host thread of its own (1:1),
    // and the timers one too. The worker sets it for the processes it makes; a fork child in the
    // same host process has its parent's (kernel_process_fork_state).
    struct KernelSched *sched;
    // M:N can use host timer threads while scheduling guest tasks itself. The
    // worker installs this before execution and outlives all signal producers.
    struct KernelSched *mn_sched;
    // A guest process that ends while its host process goes on (refactor/22-single-process.md,
    // section 15; HostProc.end_alone): its wait status with KERNEL_PROCESS_END_SET once its end is
    // asked for (kernel_process_end_request), and whether its threads were told
    // (kernel_process_end_apply), under the locks of the SIGNAL class.
    _Atomic uint32_t end_status;
    int end_applied;
    // Its exit_group has begun (Linux's SIGNAL_GROUP_EXIT, kernel_process_group_exit): its status
    // is decided, and a signal that arrives from then on is not delivered, so that none ends it
    // with another status while its host process lets go of what it held.
    _Atomic int group_exit;
    // The next process of the same host process (core/task/process_set.h).
    struct KernelProcess *set_next;
    // What the threads that left it used of the CPU (core/task/clock.h, kernel_process_cpu), under
    // a spin lock that kernel_task_link and kernel_task_unlink also take to change `tasks`, so that
    // a sum of the threads sees each once.
    KernelCpuTime cpu_ended;
    _Atomic uint32_t cpu_lock;
} KernelProcess;

enum { KERNEL_PROCESS_END_SET = 1u << 31 };

// What a thread has of ptrace's on its own side (core/task/ptrace.h): the stop it is in, and the
// system call it is in as its tracer sees it. Only the thread itself reads or writes it.
enum {
    KERNEL_TRACE_SIGNAL, // a signal-delivery-stop
    KERNEL_TRACE_ENTRY,  // a system call's entry (PTRACE_SYSCALL)
    KERNEL_TRACE_EXIT,   // its exit
    KERNEL_TRACE_EVENT,  // an event (PTRACE_EVENT_*)
    KERNEL_TRACE_SECCOMP, // its seccomp filters' SECCOMP_RET_TRACE (PTRACE_EVENT_SECCOMP), before the call
    KERNEL_TRACE_GROUP,  // where it parks for a job-control stop: the group-stop, or a trap there
};
enum {
    KERNEL_TRACE_OUTSIDE, // out of a system call: delivery goes on
    KERNEL_TRACE_BEFORE,  // in one that has not run: it runs again from its instruction, or is skipped
    KERNEL_TRACE_AFTER,   // in one that returned: what else it stops for, then delivery
};
typedef struct KernelTraceStop {
    // A stop the thread is in, of KERNEL_TRACE_* `point`, in a system call `where` says. Delivery,
    // or the call, stopped there and returned to the host, which asks kernel_signal_hold, and goes
    // on from where it stopped once the tracer restarts the thread. `syscall` is what orig_rax
    // shows, as the tracer left it.
    int stopped, point, where;
    int64_t syscall;
    // Where delivery goes on (core/task/sys_signal.c): a forced signal's (kernel_signal_fault) or
    // deliver's, with its system call `number`, whether it was `interrupted` and how it restarts
    // (GuestRestart).
    int forced;
    uint64_t number;
    int interrupted;
    int restart;
    // The system call the thread is in, as its tracer saw it enter (kernel_ptrace_syscall_enter):
    // its number and arguments, and whether its PTRACE_EVENT_EXIT (exit, exit_group) was made.
    int in_call, exit_reported;
    uint64_t call, args[6];
    // The call has not run: it stops first, with `before_event` (0: its entry) and its message, or
    // takes a signal (KERNEL_PTRACE_SIGNAL), then runs again (kernel_ptrace_before_call).
    int before;
    int32_t before_event;
    uint64_t before_message;
    // How its seccomp filters look at it as it runs again (KernelPtraceFilters, core/task/ptrace.h).
    int filters;
    // The job-control stop its process is in was reported to its tracer (a group-stop); and the
    // tracer restarted it from it (PTRACE_CONT): it runs through the stop, as Linux's does.
    int group_reported, group_left;
    // PTRACE_SINGLESTEP: step_pending arms TF as the thread leaves kernel_signal_hold; forced_tf
    // remembers that TF was set by ptrace (not the guest) so the next stop clears it before GETREGS.
    int step_pending, forced_tf;
    // x86-64 debug registers (DR0..DR7) stored per-thread for PEEKUSER/POKEUSER, and the
    // breakpoint Linux would hold for each of DR0..DR3 (GuestAbi.ptrace_debugreg_set).
    uint64_t debugreg[8];
    uint8_t debugreg_slot[4];
} KernelTraceStop;

typedef struct KernelTask {
    KernelProcess *process;
    KernelFiles private_files; // after unshare(CLONE_NEWNS), also owns the task's cwd and root
    struct KernelTaskFdTable *private_fd_table; // CLONE_THREAD without CLONE_FILES
    KernelProcess *files_owner; // a vfork temporarily changes process on this same task
    DarwinAbiThread darwin;
    // The guest's tid (gettid), from the process table: the pid for a process's first thread.
    // Once the task is in its process (kernel_task_link), changed only through kernel_task_set_tid.
    int32_t tid;
    // The thread's exit(2) status byte, reported to its tracer by thread_exit_traced.
    int32_t exit_code;
    // What its system calls have to do besides running (core/task/observe.h): the word of its
    // process table record, or `own_work` without one. Bound as it joins a process or its tid
    // changes (kernel_observe_bind); read before each call.
    _Atomic uint32_t *work;
    _Atomic uint32_t own_work;
    TaskRecording record;
    // What its system call has to do on the way out besides returning (KERNEL_EXIT_*,
    // core/task/observe.h): only this host process's threads and signal handlers write it.
    _Atomic uint32_t exit_work;
    // The thread's name, as Linux's task->comm (TASK_COMM_LEN, NUL-terminated): a new thread's is
    // its creator's, execve makes it the program's file name, prctl(PR_SET_NAME) sets it. Changed
    // only through kernel_task_set_comm, by the thread itself; read by it alone.
    char comm[16];
    // During a system call, its GuestSyscall.regs: the guest's registers, or NULL.
    struct GuestContext *regs;
    // The system call the thread is in, NULL outside one: what a sleep that begins publishes
    // (kernel_task_sleeping, /proc/ID/syscall). Only the thread itself reads or writes it.
    const GuestSyscall *call;
    // Where that call returns to, kept while its signals are delivered after it until a handler's
    // frame replaces the registers (0 otherwise): a restart moves the PC back before a stop parks
    // the thread, Linux's only after it.
    uint64_t call_pc;
    // --debug syscall-stats: what the thread's calls were since its last line (core/trace.c), or NULL.
    struct KernelSyscallStats *syscall_stats;
    int syscall_no_restart; // an interrupted operation with a finite socket timeout
    // The machine whose layouts and encodings the system call the thread is in uses, when it is not
    // its process's: a call of another instruction set (core/fs/isa_dev.h, GUEST_AARCH64 in an x86-64
    // process). 0 otherwise. Read through kernel_call_machine.
    uint16_t call_machine;
    // What the thread keeps of running another instruction set (core/fs/isa_dev.h): NULL until its
    // first VMIA_ISA_RUN, freed with the task.
    struct KernelIsaThread *isa;
    // The thread is in an IA-32 system call (int $0x80; core/syscall_ia32.c): Linux's
    // in_compat_syscall(), for what a call reads of guest memory in IA-32's layout (execve's vectors).
    uint8_t compat_call;
    uint8_t suppress_sigpipe; // Darwin SO_NOSIGPIPE / F_SETNOSIGPIPE active for current write/send
    int32_t darwin_iopolicy_types[16]; // per-thread iopolicysys values (e.g. IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES)
    // Signals (core/task/sys_signal.h): the ones this thread blocks, the ones sent to it, and its
    // alternate stack. A call that runs with a temporary mask (sigsuspend, ppoll) keeps the
    // thread's own in saved_mask until the signals it let in are delivered. Other threads read the
    // mask (a disposition's route, a process-wide signal looking for a thread to take it), so it is
    // atomic, sequentially consistent with KernelProcess.ignored (core/task/sys_signal.c, route).
    _Atomic uint64_t signal_mask;
    KernelSignalQueue pending;
    LinuxStackT altstack;
    uint64_t saved_mask;
    int has_saved_mask;
    // aarch64: the syndrome (ESR_EL1) of the thread's last fault, as Linux keeps it
    // (thread.fault_code): its frames carry an esr_context while it is not 0. Set by an engine
    // that reports a fault with the syndrome the host gave it.
    uint64_t fault_esr;
    // The blocker an interruptible wait of this thread sleeps on (core/event/waiter.h), which
    // kernel_task_interrupt wakes; a spin lock keeps it alive meanwhile.
    struct KernelThreadBlocker *sleeping;
    _Atomic uint32_t sleeping_lock;
    // The call of this thread's that waits without sleeping where it found it had to
    // (core/event/park.h); zero until its first park.
    KernelPark park;
    // The scheduler that runs this thread with others on one host thread (M:1, core/sched/sched.h):
    // a call that parks returns to it rather than waiting where it is. NULL where the thread has a
    // host thread of its own and waits in place (1:1, every native host).
    struct KernelSchedThread *sched;
    // Under a scheduler (`sched`): its sched_yield asked to give the rest of its slice up. The worker
    // running it ends the slice at the call's return (kernel_task_take_yield), or the scheduler
    // drops the request when the slice ends anyway. Only the thread's own host thread touches it.
    int yield_slice;
    // The next thread of the process (KernelProcess.tasks).
    struct KernelTask *next_task;
    // Another thread's execve ends this one (kernel_exec_end_threads): the dispatcher, or the
    // host at a safe point, ends it without returning to the guest as soon as it reaches the
    // kernel. Under the process's thread list lock (KernelProcess.tasks).
    int exiting;
    // Stopped for a snapshot, with its registers in `regs` (kernel_signal_park). Under the
    // process lock.
    int parked;
    // Its own side of ptrace (core/task/ptrace.h, KernelTraceStop).
    KernelTraceStop trace_stop;
    // The process's locks this thread holds (KERNEL_HELD_* of core/event/kernel_lock.h), the ones it
    // let go of for the sleep it is in, and how deeply kernel_block_begin calls nest. Only the
    // thread itself reads or writes them.
    unsigned locks_held;
    unsigned locks_slept;
    unsigned block_depth;
    // Where its process table record is, as kernel_task_sleeping last found it for tid
    // `sleep_tid` (the tid changes with execve, fork and vfork): its slot, or KERNEL_PID_SLOTS
    // when it has none. Only the thread itself reads or writes them.
    int32_t sleep_tid;
    uint32_t sleep_slot;
    // What its host thread had used of the CPU as it joined its process (kernel_cpu_join): the
    // process's is what it used since (core/task/clock.h). Under KernelProcess.cpu_lock.
    KernelCpuTime cpu_base;
    KernelCpuTime cpu_total; // completed slices, never another guest's CPU time
    uintptr_t cpu_worker;     // only valid between dispatch and return
    int cpu_sliced;
    // The thread's credentials (core/task/sys_cred.h): its own copy of what its process table record
    // holds, which only it changes (kernel_cred_commit). `has_cred` is 0 in a task no one gave
    // any, which then has the instance's initial ones (kernel_task_cred).
    KernelCredentials cred;
    int has_cred;
    // The program the last execve started runs in secure mode (AT_SECURE: a set-ID program).
    int secure_exec;
    // Filter chains are immutable. TSYNC installs a descendant atomically in each sibling.
    _Atomic(struct KernelSeccompFilter *) seccomp;
    // The perf events that count the thread (core/perf/perf.h), as it last looked. Only the
    // thread itself reads or writes it.
    KernelPerfTask perf;
    _Atomic unsigned seccomp_sync_nnp;
    LinuxSignalfdSiginfo seccomp_trap;
    // Syscall User Dispatch (prctl PR_SET_SYSCALL_USER_DISPATCH, core/task/syscall_user_dispatch.c).
    // When `sud_on`, a syscall whose instruction pointer is outside [sud_offset, sud_offset+sud_len)
    // is blocked with SIGSYS unless the one-byte selector at `sud_selector` reads ALLOW; a zero
    // selector blocks every out-of-range syscall. Per thread, set only for the calling thread, read
    // only by it as it runs each call. The kernel turns it off on any fork or exec of the process
    // (kernel_syscall_user_dispatch_reset, called from the fork and exec hooks in sys_signal.c).
    uint8_t sud_on;
    uint64_t sud_offset, sud_len, sud_selector;
    // The buffer the thread's reads and writes copy through (core/fd/file_io.c), kept from one
    // call to the next, `transfer_capacity` bytes; `transfer_busy` while a call uses it. The task
    // owns it, not the call: a thread that another forks away from (it is not in the child) leaves
    // no block that only its stack frame knew of. Only the thread itself uses it;
    // kernel_task_release frees it.
    void *transfer_buffer;
    size_t transfer_capacity;
    int transfer_busy;
    // What the thread's system call in progress holds while it may sleep (core/task/call_memory.h),
    // for the same reason. Only the thread itself uses it; kernel_task_release frees it.
    struct KernelCallBlock *call_memory;
    // Its tracer asked it to stop (PTRACE_INTERRUPT, an attach to a stopped thread): the trap is in
    // its process table record; this makes it a signal to take (kernel_signal_deliverable), so that
    // a wait ends and it gets to where it stops. Set by its process's relay (kernel_signal_trap).
    _Atomic uint32_t trapped;
} KernelTask;

// Pending signals for this thread or its process that the thread does not block.
uint64_t kernel_signal_deliverable(const KernelTask *task);
// Whether `task` is to end: another thread's execve or exit marked it (KernelTask.exiting), or
// SIGKILL is pending for it. What ends a killable wait (Linux's fatal_signal_pending).
int kernel_signal_fatal_pending(const KernelTask *task);

// The task whose system call this host thread runs (Linux's `current`): set as each call enters
// core/ (linux_*_syscall), for what is not handed the task, such as a signalfd's read.
extern _Thread_local KernelTask *kernel_current;

// The machine in whose layouts the system call `task` is in reads and writes guest memory (struct
// stat, the open flags' bits, the IPC structures): `own`, its process's or its files', unless the
// call is one of another instruction set (KernelTask.call_machine).
static inline GuestMachine kernel_call_machine(const KernelTask *task, GuestMachine own) {
    return task && task->call_machine ? (GuestMachine)task->call_machine : own;
}

// Whether the thread's sched_yield asked to end its slice (KernelTask.yield_slice), and the request
// taken: a worker asks at a system call's return, where it can end the slice.
// Linux's in_compat_syscall(): the thread is in an IA-32 system call (KernelTask.compat_call).
static inline int kernel_compat_call(const KernelTask *task) { return task && task->compat_call; }

// What a new process (fork, vfork) is as its parent is: the architecture it runs, its ABI, what
// else it can run, and its vDSO's signal return.
static inline void kernel_process_inherit_kind(KernelProcess *child, const KernelProcess *parent) {
    child->machine = parent->machine;
    child->abi = parent->abi;
    if (parent->abi == &parent->darwin_abi) {
        child->darwin_abi = parent->darwin_abi;
        child->linux_abi = parent->linux_abi;
        child->abi = &child->darwin_abi;
    }
    child->dual_isa = parent->dual_isa;
    child->compat = parent->compat;
    child->vdso_sigreturn = parent->vdso_sigreturn;
    child->vdso_sigreturn_legacy = parent->vdso_sigreturn_legacy;
    child->signal_layout = parent->signal_layout;
}

static inline int kernel_task_take_yield(KernelTask *task) {
    int asked = task->yield_slice;
    task->yield_slice = 0;
    return asked;
}

#endif
