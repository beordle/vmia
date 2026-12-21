#ifndef VMIA_CORE_PTRACE_H
#define VMIA_CORE_PTRACE_H

// ptrace (refactor/32-ptrace.md), the same on every host. A thread's tracing is in the instance's
// process table (KernelPtraceRecord, core/instance/process_table.h), beside its pid and its wait
// status, where its tracer in any host process reads and changes it. A ptrace-stop is the thread
// held where it is (kernel_ptrace_hold, the host's kernel_signal_hold) until its tracer restarts
// it: it waits on its record's `wake` word, its locks let go of, and answers its tracer's requests
// as they come; the tracer's wait finds the stop in the table, as it finds a child's.
//
// Done: PTRACE_TRACEME, ATTACH, SEIZE, DETACH, CONT, KILL, SETOPTIONS, GETEVENTMSG, GETSIGINFO,
// SETSIGINFO; signal-delivery-stops (a signal the thread ignores stops it too), and the signal the
// tracer's restart passes on, suppresses or replaces; a tracer that ends lets its tracees go.
// Registers and memory: PEEK/POKE TEXT, DATA and USER, GET/SET REGS and FPREGS, GET/SET REGSET
// (NT_PRSTATUS, NT_PRFPREG), GET/SET SIGMASK, GET_SYSCALL_INFO, which the stopped tracee answers
// itself, in its own host process, but for its memory, which its process's relay reads and writes
// (core/task/remote.h). System call stops (PTRACE_SYSCALL, TRACESYSGOOD; a call skipped or
// replaced at its entry) and the events of fork, vfork, clone, execve, vfork's end and exit, with
// the new thread or process traced from its start; the end of a tracee its tracer is told of first.
// PTRACE_INTERRUPT and LISTEN, and the group-stop of a traced thread. seccomp's SECCOMP_RET_TRACE
// (PTRACE_EVENT_SECCOMP). Not yet (EIO): single steps, hardware debug registers.
//
// System call stops (refactor/32-ptrace.md, step 3). A call never waits for its tracer inside: a
// stop at its entry, or before it runs at all (an event, a new tracee's SIGSTOP), is made on its
// way out without running it (kernel_ptrace_syscall_enter; after seccomp's look,
// kernel_ptrace_seccomp and kernel_ptrace_syscall_run; then kernel_ptrace_before_call), and the
// guest runs the call again from its instruction once the tracer restarts it, with the registers
// the tracer left (GuestAbi.syscall_rerun), unless the tracer made orig_rax -1 (skipped). Its exit
// stop, and its events, are made on its way out after it ran (kernel_ptrace_after_call).

#include "core/task/cred.h"
#include "core/event/park.h"
#include "core/task/signal.h"

struct KernelTask;
struct GuestContext;

typedef struct {
    uint32_t uid, euid, suid, fsuid, gid, egid, sgid, fsgid;
    KernelUserNamespaceId user_namespace;
    uint64_t permitted, effective;
} KernelPtraceCredentials;

// Linux event numbers are also the bit positions in PTRACE_O_TRACE*.
typedef enum {
    KERNEL_PTRACE_EVENT_FORK = 1,
    KERNEL_PTRACE_EVENT_VFORK,
    KERNEL_PTRACE_EVENT_CLONE,
    KERNEL_PTRACE_EVENT_EXEC,
    KERNEL_PTRACE_EVENT_VFORK_DONE,
    KERNEL_PTRACE_EVENT_EXIT,
    KERNEL_PTRACE_EVENT_SECCOMP,
    KERNEL_PTRACE_EVENT_STOP = 128,
    // Not Linux's: a signal the thread sends itself where it would stop with an event, with the
    // signal's number: the SIGSTOP a new tracee starts with (unless seized: EVENT_STOP), and the
    // SIGTRAP of an execve without PTRACE_O_TRACEEXEC. With no number, nothing is sent: what
    // goes on is only the event's system call (an execve's of a seized thread without the option).
    KERNEL_PTRACE_SIGNAL = 0x10000,
} KernelPtraceEvent;

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *creds);
// Which of the caller's identities ptrace_may_access compares with the target's: its real one
// (PTRACE_MODE_REALCREDS: ptrace, process_vm_readv, perf) or its file system one (PTRACE_MODE_FSCREDS:
// what a file of /proc opens, /proc/PID/mem).
enum { KERNEL_PTRACE_REALCREDS = 0, KERNEL_PTRACE_FSCREDS = 1 };
// ptrace_may_access with PTRACE_MODE_ATTACH and `creds` (KERNEL_PTRACE_*): 0, or -EPERM.
int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable,
                             int creds);

// ptrace_may_access with PTRACE_MODE_ATTACH and `creds` (KERNEL_PTRACE_*) of thread `target`
// (canonical tid) by `task`: its credentials against the target's, and whether the target's process
// is dumpable. 0, -EPERM, -ESRCH.
int kernel_ptrace_may_access(struct KernelTask *task, int32_t target, int creds);
// ptrace(2) with the guest's arguments.
int64_t kernel_sys_ptrace(struct KernelTask *task, const uint64_t args[6]);
// Whether a tracer traces the thread.
int kernel_ptrace_traced(const struct KernelTask *task);
// A signal-delivery-stop, in three steps, so that nothing of it waits on a C stack
// (refactor/35-exec-phases.md, section 4). Signal delivery (core/task/sys_signal.c) calls them; a
// host asks only kernel_signal_hold, which asks kernel_ptrace_hold first.
//
// kernel_ptrace_stop_signal: the thread, about to deliver the signal in *info after system call
// `syscall` (-1: out of one), stops for its tracer: 1 when it is now stopped (task->trace_stop),
// and delivery returns to the host where it is; 0 when it delivers *info at once (nobody traces
// it, SIGKILL).
int kernel_ptrace_stop_signal(struct KernelTask *task, int64_t syscall, const LinuxSignalfdSiginfo *info);
// The stop asked once, with the registers the guest continues with in `regs` (those delivery
// had): answers the tracer's requests queued so far; 0 once the tracer has restarted the thread or
// let it go, or when it is not stopped; else 1 with in *wait what to wait for (core/event/park.h,
// kernel_hold_wait) before it asks again. The tracer's requests are answered under the locks
// delivery holds (the SIGNAL class's), which the wait lets go of meanwhile (the process table
// host's wait, which lets go of what kernel_current holds).
int kernel_ptrace_hold(struct KernelTask *task, struct GuestContext *regs, KernelHoldWait *wait);
// Once kernel_ptrace_hold returned 0: the stop is over. Returns the signal to deliver now (0:
// none), with *info as the tracer left it.
int kernel_ptrace_resume(struct KernelTask *task, LinuxSignalfdSiginfo *info);
// Called as the thread leaves kernel_signal_hold back to guest code: arms the trap flag when its
// tracer restarted it with PTRACE_SINGLESTEP.
void kernel_ptrace_apply_step(struct KernelTask *task, struct GuestContext *regs);
// The thread is to end (KernelTask.exiting, set before): a stop for its tracer it is held in ends
// (kernel_process_end_apply, a process that ends alone in its host process).
void kernel_ptrace_end(struct KernelTask *task);

// ---- System call stops and events -----------------------------------------------------------------

// A system call `number` with `args` of a traced thread, before anything else looks at it (core's
// dispatcher, core/syscall.c, for KERNEL_WORK_PTRACE): 1 when it does not run now, but stops first
// or takes a signal; the dispatcher returns -ENOSYS, and the call's way out (kernel_syscall_exit)
// does the rest (kernel_ptrace_before_call). 0: it runs.
int kernel_ptrace_syscall_enter(struct KernelTask *task, uint64_t number, const uint64_t args[6]);
// The same call, once seccomp's filters let it run, as it is about to (the dispatcher, for
// KERNEL_WORK_PTRACE): 1 when it stops first, as kernel_ptrace_syscall_enter's do: the
// PTRACE_EVENT_EXIT of exit and exit_group (Linux's do_exit, which seccomp's look precedes).
int kernel_ptrace_syscall_run(struct KernelTask *task, GuestMachine machine, uint64_t number, const uint64_t args[6]);
// The way out of a call that did not run (KernelTraceStop.before), under the SIGNAL class's locks,
// with the registers of its call `number`: 1 when the thread is stopped now (kernel_signal_hold
// goes on); 0 when it took a signal instead, and runs the call again once delivery is done.
int kernel_ptrace_before_call(struct KernelTask *task, struct GuestContext *regs, uint64_t number);
// The way out of a call that ran and returned into `regs`, under the SIGNAL class's locks: the
// stops it makes before delivery (an event, then its exit stop), one at a time. 1 when it is stopped.
int kernel_ptrace_after_call(struct KernelTask *task, struct GuestContext *regs);
// Out of a system call (a safe point), before delivery: 1 when it stops for an event first.
int kernel_ptrace_outside(struct KernelTask *task, struct GuestContext *regs);
// What follows a stop that is not a signal-delivery-stop, once the tracer restarted the thread
// (kernel_ptrace_resume, with its signal posted): KERNEL_TRACE_HELD, it stopped again;
// KERNEL_TRACE_RERUN, the call runs again (registers rewound), nothing more now;
// KERNEL_TRACE_DELIVER, delivery goes on as after a call (KernelTraceStop's number, interrupted,
// restart).
// KERNEL_TRACE_LISTEN, it stays where it parks for its job-control stop (PTRACE_LISTEN).
enum { KERNEL_TRACE_HELD, KERNEL_TRACE_RERUN, KERNEL_TRACE_LISTEN, KERNEL_TRACE_DELIVER };
int kernel_ptrace_go_on(struct KernelTask *task, struct GuestContext *regs);
// Where the thread parks for a job-control stop of its process (`signal`, the stop signal; 0 once
// it is over), before it waits there (kernel_signal_hold): 1 when it stops for its tracer instead,
// as Linux's do_signal_stop and do_jobctl_trap make it: a trap its tracer asked for, its group-stop
// (once per job-control stop: PTRACE_EVENT_STOP with the stop signal for a seized thread), or, as
// the stop ends while it listens, PTRACE_EVENT_STOP with SIGTRAP. Restarted from one, it runs
// through the stop (KernelTraceStop.group_left), unless it listens.
int kernel_ptrace_group_stop(struct KernelTask *task, struct GuestContext *regs, int signal);
// Which event a clone with `flags` (its exit signal in the low byte) makes, as Linux's kernel_clone
// decides: VFORK, CLONE (an exit signal other than SIGCHLD) or FORK; 0 for CLONE_UNTRACED.
int kernel_ptrace_clone_event(uint64_t flags);
// Thread `child` (canonical tid), new, made by the calling thread's clone as `event` says: traced as
// the caller is when its tracer asked for the event, and stopped as it starts. 1 when it is.
int kernel_ptrace_inherit(struct KernelTask *task, int32_t child, int event);
// The calling thread (canonical tid `parent`), whose clone made `child` as `event` says, stops
// for its tracer with the event: on its way out of the clone, or, with `now`, at once (vfork: the
// thread runs the child first, and takes the stop up as it is back).
void kernel_ptrace_cloned(struct KernelTask *task, int32_t parent, int32_t child, int event, int now);
// The only thread of a process just made by fork, whose task is a copy of its parent's: it is in no
// system call and no stop (Linux's copy_process clears the child's syscall tracing), so that its
// first syscall stop is an entry.
void kernel_ptrace_forked(struct KernelTask *task);
// How the seccomp filters look at the system call the thread is in, as it runs again after a stop
// (taken: asked once, at each look).
typedef enum {
    KERNEL_PTRACE_FILTERS_LOOK,   // as at any call
    KERNEL_PTRACE_FILTERS_AGAIN,  // from its PTRACE_EVENT_SECCOMP stop: their SECCOMP_RET_TRACE lets it
                                  // run (Linux's recheck_after_trace)
    KERNEL_PTRACE_FILTERS_PASSED, // from a stop made once they let it run (PTRACE_EVENT_EXIT): not again
} KernelPtraceFilters;
KernelPtraceFilters kernel_ptrace_filters(struct KernelTask *task);
// SECCOMP_RET_TRACE for the call, with the filter's data (Linux's __seccomp_filter): the call fails
// with ENOSYS; under a tracer that asked for PTRACE_O_TRACESECCOMP it stops with
// PTRACE_EVENT_SECCOMP first, on its way out, and runs again as the tracer left it.
void kernel_ptrace_seccomp(struct KernelTask *task, uint32_t data);
// The first thread of a program that an execve started in a new worker (an exec record's,
// core/task/exec_record.h): it is still in that execve, which its event carries, and looks before
// it runs (KernelTask.trapped), to finish the call as its return would: the event's stop, then its
// exit stop.
void kernel_ptrace_program_started(struct KernelTask *task);
// The thread goes on as `to`, a new task of a new process in this host process (a vfork child's
// execve: kernel_inprocess_exec), before the execve's point of no return: `to` is in the system
// call `from` is in, which `from` is no longer in.
void kernel_ptrace_take_over(struct KernelTask *to, struct KernelTask *from);
// The thread's execve succeeded, with its tid `former` before (Linux's ptrace_event(EXEC)): it
// stops with PTRACE_EVENT_EXEC, or sends itself SIGTRAP (not seized). The call goes on with the
// event, in whichever worker runs the new program: the exit stop is made where it is taken.
void kernel_ptrace_exec(struct KernelTask *task, int32_t former);
// The thread is back from its vfork child `child` (kernel_vfork_join): PTRACE_EVENT_VFORK_DONE.
void kernel_ptrace_vfork_done(struct KernelTask *task, int32_t child);

#endif
