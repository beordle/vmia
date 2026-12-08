#ifndef VMIA_CORE_PTRACE_H
#define VMIA_CORE_PTRACE_H

// ptrace (refactor/32-ptrace.md), the same on every host. A thread's tracing is in the instance's
// process table (KernelPtraceRecord, core/instance/process_table.h), beside its pid and its wait
// status, where its tracer in any host process reads and changes it. A ptrace-stop is the thread
// held where it is (kernel_ptrace_hold, the host's kernel_signal_hold) until its tracer restarts
// it: it waits on its record's `wake` word, its locks let go of, and answers its tracer's requests
// as they come; the tracer's wait finds the stop in the table, as it finds a child's.
//
// Done: PTRACE_TRACEME, ATTACH, SEIZE, DETACH, CONT, KILL, SETOPTIONS (kept), GETEVENTMSG,
// GETSIGINFO, SETSIGINFO; signal-delivery-stops (a signal the thread ignores stops it too), and the
// signal the tracer's restart passes on, suppresses or replaces; a tracer that ends lets its
// tracees go. Registers and memory: PEEK/POKE TEXT, DATA and USER, GET/SET REGS and FPREGS,
// GET/SET REGSET (NT_PRSTATUS, NT_PRFPREG), GET/SET SIGMASK, which the stopped tracee answers
// itself, in its own host process, but for its memory, which its process's relay reads and writes
// (core/task/remote.h). Not yet (EIO): system call stops, events, single steps, hardware debug
// registers.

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
    KERNEL_PTRACE_EVENT_STOP = 128,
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
// The thread is to end (KernelTask.exiting, set before): a stop for its tracer it is held in ends
// (kernel_process_end_apply, a process that ends alone in its host process).
void kernel_ptrace_end(struct KernelTask *task);

#endif
