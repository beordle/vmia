#ifndef ELF_RUNTIME_CORE_SYS_SIGNAL_H
#define ELF_RUNTIME_CORE_SYS_SIGNAL_H

// Signals (refactor/04-kernel.md, 4b): dispositions and masks (rt_sigaction, rt_sigprocmask, the
// mask ppoll, pselect6 and epoll_pwait run with, what execve resets), pending signals, and their
// delivery when a system call ends. A process can share dispositions with another process.
// The mask, alternate stack and thread-directed signals belong to KernelTask.
//
// Signals come in through kernel_signal_post, which a host signal handler may call: the host
// catches every signal the guest does not ignore or a thread blocks (HostProc.route_signal), and
// the kernel decides as they arrive what they do, by the disposition and the receiving thread's
// mask. Signals one process sends another wait in the process table for the host process that runs
// the receiver (kernel_process_signal, kernel_signal_receive). They are
// delivered at the end of a system call (kernel_syscall_exit), where the engine hands core/ the guest's registers:
// the call is restarted or fails with EINTR, and a frame for each handler goes on the guest's
// stack (GuestAbi.signal_frame_push), which rt_sigreturn takes off again.
//
// Callers serialize all but kernel_signal_post with the process's SIGNAL locks. Members sharing
// dispositions use the same locks.

#include "core/event/park.h"
#include "core/instance/process_table.h"
#include "core/task/task.h"

typedef struct GuestContext GuestContext;

enum {
    KERNEL_SIG_DFL = 0,
    KERNEL_SIG_IGN = 1,
    KERNEL_SIGKILL = 9,
    KERNEL_SIGSEGV = 11,
    KERNEL_SIGSTOP = 19,
};

// What no mask can block: SIGKILL and SIGSTOP.
#define KERNEL_SIGNAL_UNBLOCKABLE ((UINT64_C(1) << (KERNEL_SIGKILL - 1)) | (UINT64_C(1) << (KERNEL_SIGSTOP - 1)))

// rt_sigaction(signal, act, oldact, sigsetsize), the pointers guest addresses.
int64_t kernel_sigaction(KernelTask *task, uint64_t signal, uint64_t act, uint64_t oldact, uint64_t sigsetsize);
// rt_sigprocmask(how, set, oldset, sigsetsize).
int64_t kernel_sigprocmask(KernelTask *task, uint64_t how, uint64_t set, uint64_t oldset, uint64_t sigsetsize);

// Sets the thread's mask, leaving out what cannot be blocked; returns the one it replaces.
uint64_t kernel_signal_swap_mask(KernelTask *task, uint64_t mask);
// The temporary mask of a wait that takes one (ppoll, pselect6, epoll_pwait), as Linux's
// set_user_sigmask: in force from kernel_signal_wait_mask_begin to the end of the call. With
// kernel_signal_wait_mask_end the thread's own comes back at once unless the call failed with
// EINTR; then it stays in force until the signals it let in are delivered (kernel_syscall_exit),
// whose handlers' frames hold the thread's own (restore_saved_sigmask_unless). Given back at once,
// a signal the wait let in would stay pending and blocked, and the next wait would end at once
// for it again: GNU make's jobserver loop (pselect6 with SIGCHLD let in) spun so. A call that
// parks (core/event/park.h) keeps the mask in force while it waits and when it runs again.
void kernel_signal_wait_mask_begin(KernelTask *task, uint64_t mask);
void kernel_signal_wait_mask_end(KernelTask *task, int64_t result);

// Dispositions under the SIGNAL class's locks. The async arrival path reads the process's
// handler cache instead. A copy is used for fork, exec handoff and snapshot serialization.
const LinuxSigAction *kernel_signal_action(const KernelProcess *process, int signal);

// What /proc/PID/status shows of a thread's signals (Linux's task_sig): the thread's own pending
// signals (SigPnd) and its process's (ShdPnd), the ones it blocks (SigBlk), and the ones its
// process ignores (SigIgn) and catches (SigCgt); `queued` counts the signals pending for both,
// each queued one (SigQ's first number, which Linux counts for the user: core counts the process's).
typedef struct {
    uint64_t pending, shared, blocked, ignored, caught;
    uint32_t queued;
} KernelSignalStatus;
// Of thread `task`: under the SIGNAL class's locks, or by the thread itself.
void kernel_signal_status(const KernelTask *task, KernelSignalStatus *out);
// Thread `tid` of `process`, or of a vfork child one of its threads runs (that child's task); NULL
// when there is none. Under the SIGNAL class's locks, which keep the thread list.
KernelTask *kernel_signal_thread(KernelProcess *process, int32_t tid);
int kernel_signal_set_action(KernelProcess *process, int signal, LinuxSigAction update);
void kernel_signal_default_mask(KernelTask *task, uint64_t mask);
void kernel_signal_copy_actions(const KernelProcess *process, LinuxSigAction actions[64]);
// CLONE_CLEAR_SIGHAND for a child's private table, including a fork handoff.
void kernel_signal_clear_actions(LinuxSigAction actions[64]);
void kernel_signal_inherit_actions(KernelProcess *process, const KernelProcess *parent);
int kernel_signal_share_actions(KernelProcess *parent, KernelProcess *child);
void kernel_signal_unshare_actions(KernelProcess *process);

// execve: handled signals go back to their default action; ignored ones stay ignored. The
// thread's alternate stack is gone with the old program.
void kernel_signal_on_exec(KernelTask *task);
// fork, in the child: nothing is pending in a new process. Clone flags can also clear dispositions.
void kernel_signal_on_fork(KernelTask *task, uint64_t flags);
// Tells the host the guest's disposition of every signal (HostProc.route_signal), as after the
// host's own were lost or changed: at the start, or when a vfork child gave its parent's back.
void kernel_signal_route_all(KernelProcess *process);

// Signal info->ssi_signo (0 does nothing) arrives for thread `task` (to HOST_SIGNAL_THREAD) or
// its process, `task` then being the thread the host gave it to, or NULL. What the guest's
// disposition and the thread's mask say happens at once: it is dropped, or the host carries out
// its default action; otherwise it is pending, the threads waiting for signals wake, and the
// thread that is to take it is interrupted (HostThread.interrupt). A process-directed signal that
// `task` blocks is passed on: `task` is interrupted, and when it delivers its own signals it
// interrupts a thread that does not block it, as Linux's complete_signal picks one. A signal for
// thread `task` as a thread of `process` while it runs a vfork child of that process waits until
// the thread is back (core/task/vfork.h). One that would end a vfork child waits for its thread to
// deliver it, which ends the child alone. 0, or -EAGAIN when a queued signal finds no room.
// Async-signal-safe: the host's signal handlers call it.
int kernel_signal_post(KernelProcess *process, KernelTask *task, HostSignalTarget to, const LinuxSignalfdSiginfo *info);
// A child's signal (its SIGCHLD, or the exit signal a clone asked for) for `process`, from the
// process table: posted to the process as Linux's complete_signal picks a thread. With a handler,
// one that does not block it; with the default action (which ignores SIGCHLD), one that blocks
// it, which keeps it pending for sigwait or a signalfd. `fallback`, the thread it is for (the one
// that waits for the child, say) when known, comes first if it fits, and takes it when no thread
// of process->tasks does (a host that keeps no thread list there). An ignored one is dropped. A
// signalfd reading it wakes. Not async-signal-safe: under the process's SIGNAL locks, which keep
// the thread list.
void kernel_signal_post_child(KernelProcess *process, KernelTask *fallback, const LinuxSignalfdSiginfo *info);
// Takes `process`'s child signal out of the table's mailbox (kernel_ptable_take_child_signal) and
// posts it (kernel_signal_post_child) for the child's parent thread, or `fallback` when that is not
// one of process->tasks. The one way a published SIGCHLD reaches the guest, whoever
// takes it: the host's watch for the mailbox, or a wait that found the child (KernelProcessTableHost
// .receive). The mailbox holds at most one, as Linux keeps one standard signal pending, and taking
// empties it, so a change of a child is posted once however many of them look. 1 when one was
// taken. Under the process's SIGNAL locks, which every taker holds from the take to the post: a wait that finds the mailbox empty because another
// taker has it does not return before the signal is pending, as Linux makes it pending before
// the child can be waited for.
int kernel_signal_receive_children(KernelProcessTable *table, KernelProcess *process, KernelTask *fallback);
// Posts the signals other processes queued in the table (kernel_ptable_queue_signal) for the
// processes this host process runs: `process`, its own, and the vfork children its threads run
// (KernelProcess.vfork_first). One for a thread goes to that thread, as the thread of the process it
// was sent to; one for a process to a thread that does not block it, as Linux's complete_signal
// picks one. Under the process's SIGNAL locks, which keep the thread lists.
void kernel_signal_receive(KernelProcessTable *table, KernelProcess *process);
// The same from a host thread that runs no task (the relay of the instance's doorbell,
// KernelWake.receive): it takes the process's SIGNAL locks, or KernelLocks.host, for the time.
// `process` is the KernelProcess *.
void kernel_signal_relay(void *process);
// The thread woke from a system call's wait that it is to wait in again unless something is for it
// now (core/syscall.c, run_call), with no lock held: an interrupt it was sent is answered
// (HostThread.interrupt_seen) and the process-directed signals it was chosen for but blocks go on
// to threads that do not (as kernel_syscall_exit passes them on); the call, run again, then sees a
// signal it can take (kernel_park_hold). Linux's recalc_sigpending.
void kernel_signal_recalc(KernelTask *task);
// A thread left the process (kernel_task_unlink): the signals for the process that it may have been
// chosen to take go to threads that can (Linux's retarget_shared_pending), each interrupted.
void kernel_signal_retarget(KernelProcess *process);
// The thread a signal for the process goes to, as Linux's complete_signal picks it: the one the
// pid names when it does not block it, else another that does not, else any (which passes it on);
// NULL for a process with no thread left. Under the SIGNAL class's locks, which keep the list.
KernelTask *kernel_signal_receiver(KernelProcess *process, int signal);
// The host's controlling terminal sent the host process `process` is (the root of its vfork
// chain) `signal` (SI_KERNEL: a typed ^C, ^\ or ^Z, or SIGWINCH), as it sends every worker of the
// instance (core/task/sys_process.h, "Terminals"): the relay posts it to each process this host
// process runs that is in the foreground group of terminal `terminal`
// (kernel_terminal_signal_reaches). Async-signal-safe: it only marks the signal and rings the
// process's doorbell.
void kernel_signal_from_terminal(KernelProcess *process, uint32_t terminal, int signal);
// Posts SIGPIPE for a guest write whose provider observed a broken pipe.
void kernel_signal_broken_pipe(KernelTask *task);
// The process is shown `model` (abi/cpu_model.h): its signal frames are laid out as on that CPU
// (abi/signal_layout.h). Workers call it when they choose the model, and a snapshot's restore with
// the model it recorded. 0, or -1 for a model whose frames cannot be laid out (the process keeps
// the layout it had).
int kernel_signal_set_cpu(KernelProcess *process, const GuestCpuModel *model);
// The end of system call `number`, which returned `result`, in the registers the engine handed
// over (task->regs; nothing happens without them): the result in its register, the call
// restarted or made to fail with EINTR where a signal interrupted it, and the deliverable
// signals delivered: default actions carried out by the host, handlers entered. The host calls
// it last, once its own part of the call is done, and then lets go of the call's locks
// (kernel_lock_release); when it delivers, it adds the SIGNAL class's locks to them first. The
// same goes for kernel_signal_deliver and kernel_signal_fault: a default action that ends a vfork
// child the thread runs ends the delivery, and the host then ends the child and joins it
// (core/task/vfork.h, kernel_vfork_killed). Returns 0 when the call only returned its value (its
// thread's KERNEL_EXIT_* were clear, core/task/observe.h): no delivery happened and nothing parks
// it, so the host skips what follows a delivery (kernel_vfork_killed, kernel_signal_park); 1 otherwise.
int kernel_syscall_exit(KernelTask *task, uint64_t number, int64_t result);
// Writes what a system call of `task` returned into `regs`, as its program's system has it: a Linux
// program's by its ABI (GuestAbi.syscall_return), another's by its personality.
void kernel_syscall_return(KernelTask *task, GuestContext *regs, int64_t result);
// Whether the kernel delivers the signals of `process` (it has an ABI and a host that carries out
// default actions): what a call's way out needs to do anything but return its value.
int kernel_signal_delivers(const KernelProcess *process);
// Thread `tid` of `process` (or the thread that runs vfork child `process`) looks at the trap its
// tracer set in its record (PTRACE_INTERRUPT, core/task/ptrace.h): it counts as having a signal to
// take (KernelTask.trapped), and is interrupted, so that its wait ends or it reaches a safe point,
// and a parked one looks again. Its process's relay calls it, with the SIGNAL class's locks. 0, or
// -ESRCH when the thread is not there.
int kernel_signal_trap(KernelProcess *process, int32_t tid);
// The same delivery where guest code was interrupted between two instructions, with no system
// call ending (an engine that stops guest code for a host signal): the registers in task->regs.
void kernel_signal_deliver(KernelTask *task);
// A synchronous signal that the guest instruction at task->regs raised (a fault or a trap:
// SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, with Linux's si_code and fault address), as Linux's
// force_sig_fault: one the thread blocks or ignores gets its default action back and is unblocked,
// for it cannot be put off. Its handler is entered first, then the other deliverable signals are
// delivered as kernel_signal_deliver does; with the default action, the process ends.
void kernel_signal_fault(KernelTask *task, int signal, int32_t code, uint64_t address);
void kernel_signal_fatal(KernelProcess *process, int signal);

// A guest process that ends while its host process goes on (refactor/22-single-process.md,
// section 15). kernel_process_end_request records its wait status `status` (the first one asked
// for wins) and rings the host process's doorbell, whose relay applies it; async-signal-safe.
// kernel_process_end_apply, under the locks of the SIGNAL class, marks each of its threads ending
// (KernelTask.exiting), with a SIGKILL pending to end its waits, and interrupts it: each ends as it
// reaches the kernel, as another thread's execve ends it. Nothing when no end was asked for, or the
// threads were told already. kernel_process_ending: the wait status asked for, or -1.
void kernel_process_end_request(KernelProcess *process, int32_t status);
// The process's exit_group has begun: from now on no signal is delivered to it, nor pending, as
// Linux's prepare_signal drops each once SIGNAL_GROUP_EXIT is set. Its status is the one exit_group
// gave, whatever arrives while its threads and files are let go of. Async-signal-safe.
void kernel_process_group_exit(KernelProcess *process);
void kernel_process_end_apply(KernelProcess *process);
int32_t kernel_process_ending(const KernelProcess *process);
// Stopping every thread of a process but one, so that none runs guest code: execve ends them
// (kernel_exec_end_threads, as Linux's de_thread), a snapshot parks them until they may go on
// (kernel_signal_freeze). One primitive does both, kernel_signal_stop_others; they differ only in
// what becomes of a thread where it next reaches the kernel.
typedef enum {
    // Each is marked exiting with SIGKILL pending, so that the kernel's waits it sleeps in end;
    // the host ends it where it reaches the kernel (the dispatcher's GUEST_EXIT_THREAD, or a safe
    // point), and it leaves the thread list (kernel_task_unlink).
    KERNEL_STOP_END,
    // The process is freezing (KernelProcess.freezing): every thread counts as having a signal to
    // take (kernel_signal_deliverable, as SIGSTOP), so the kernel's waits end with EINTR, and a
    // system call that ends so is restarted as one a signal without a handler interrupts, or fails
    // with EINTR where it never restarts (GuestAbi.restart_kind). The host parks each thread where
    // it reaches the kernel (kernel_signal_park) until kernel_signal_thaw.
    KERNEL_STOP_PARK,
} KernelStopHow;

// Stops every thread of the process (KernelProcess.tasks) but `task`, which holds the SIGNAL
// class's locks or more: marks them as `how` says and interrupts them (HostThread.interrupt), lets
// go of its locks while it waits (kernel_block_begin), wakes as a thread leaves the list or parks
// (kernel_signal_stop_woken), and interrupts the ones still running every 10 ms, since an
// interrupt can come before the host call it is to end starts to sleep. Holds its locks again on
// return. `task` need not be in the list (a snapshot's freezer). 0 once every other thread has
// left (KERNEL_STOP_END) or is parked or ending (KERNEL_STOP_PARK); -EINTR when another thread's
// execve ends `task` meanwhile: the dispatcher then ends it.
//
// KERNEL_STOP_END where the call may park (core/event/park.h: execve's, refactor/35-exec-phases.md)
// parks rather than waits, KERNEL_PARK: on the process's signal_events, which a thread that leaves
// the list changes, until 10 ms pass, killable (kernel_park_hold_word_killable): the call's run
// again marks and interrupts the threads still there again and looks again.
int kernel_signal_stop_others(KernelTask *task, KernelStopHow how);
// A thread left the list, or a thread that ran a vfork child is back: every
// kernel_signal_stop_others waiting looks again (two wait at once when an execve's begins during a
// freeze's), and a parked execve's. Under the thread list's locks.
void kernel_signal_stop_woken(KernelProcess *process);
// The waits on the process's signal_events look again (HostThread.signal_posted): a parked wait
// whose condition changed by other means than a signal (kernel_exec_started).
void kernel_signal_events_changed(KernelProcess *process);
// The parked wait's sleep on the process's signal_events (KernelParkWordWait, `context` the
// KernelProcess): the host's (HostThread.wait_signal), until `deadline_ns`.
int kernel_signal_word_wait(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen,
                            int64_t deadline_ns);

// Snapshots (core/snapshot/snapshot.h): kernel_signal_stop_others(freezer, KERNEL_STOP_PARK), after which
// the process stays frozen until kernel_signal_thaw lets its threads go on.
void kernel_signal_freeze(KernelTask *freezer);
void kernel_signal_thaw(KernelProcess *process);
// A debugger's all-stop (engine/shadow/gdb_rsp.h, refactor/40-vdebug.md section 3): `task`, a
// thread that stops for the debugger with the registers `regs` and none of the process's locks
// held (kernel_lock_acquire; an engine that holds a lock of its own lets go of it first), first
// waits for a freeze already going on to end (another thread's stop, a snapshot), parked as
// kernel_signal_park parks it, and then freezes the others as a snapshot does
// (KERNEL_STOP_PARK): each parks where it next reaches the kernel, its registers in its
// task->regs, which it continues with. Returns 0 with the process frozen and no lock held;
// -EINTR when `task` is ending meanwhile (another thread's execve or exit_group), and
// -EDEADLK when it holds locks: nothing is frozen then.
int kernel_debug_stop_others(KernelTask *task, GuestContext *regs);
// While the process is frozen by kernel_debug_stop_others: `each` for `task`, then for every other
// thread that parked, in the order of the thread list, with its registers (NULL for `task`, whose
// are the caller's). A thread that was ending is not among them. Takes and lets go of the locks.
void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context);
// Ends the freeze: the threads go on, each with what its task->regs then holds. No lock held
// before or after.
void kernel_debug_resume_others(KernelTask *task);

// The same freeze where no thread may wait for it (M:1: the scheduler, core/sched/sched.h, which
// runs between two slices with no lock held): kernel_signal_freeze_begin marks the process freezing
// and interrupts its threads, and returns; kernel_signal_frozen says whether every thread has
// parked or is ending, the test kernel_signal_freeze waits for.
void kernel_signal_freeze_begin(KernelProcess *process);
int kernel_signal_frozen(const KernelProcess *process);
// Where the host stops a thread of a freezing process: at the end of a system call, after
// kernel_syscall_exit when that returned 1 (a freeze or a stop interrupts each thread,
// KERNEL_EXIT_SIGNAL), and at a safe point, after signal delivery, with the registers the guest
// continues with (`regs`), before the host lets go of the call's locks (kernel_lock_release).
// Returns at once when the process is not freezing; otherwise it takes the SIGNAL class's locks,
// parks, and returns once the process thaws, with the locks dropped meanwhile
// (HostThread.wait_signal) and `regs` in task->regs for the snapshot. A stop signal's stop
// (job control) parks the same way until SIGCONT. So does a traced thread's signal-delivery-stop
// (core/task/ptrace.h), first: delivery returns to the host where the thread stops for its tracer,
// and goes on here once the tracer restarts it; the host calls this after every delivery
// (kernel_syscall_exit that returned 1, kernel_signal_deliver, kernel_signal_fault), with the
// registers that delivery had, and after it looks whether a vfork child was ended
// (kernel_vfork_killed).
void kernel_signal_park(KernelTask *task, GuestContext *regs);
// The same stop asked once (refactor/35-exec-phases.md, section 4), for a host that does not
// sleep in place: 0 when the thread goes on (it is not held, or no longer); 1 when it stays
// parked, with in *wait what to wait for (core/event/park.h, kernel_hold_wait) before it asks
// again with the same `regs`. The first call that returns 1 takes the SIGNAL class's locks, as
// kernel_signal_park; the wait is to let go of them (HostThread.wait_signal lets go of what
// kernel_current holds) and the host releases them after the 0 (kernel_lock_release).
// kernel_signal_park is this in a loop. A signal-delivery-stop is asked first
// (kernel_ptrace_hold); once it is over, delivery goes on here, and may stop again. A vfork child
// that delivery ended is not held: 0, and the host ends it.
int kernel_signal_hold(KernelTask *task, GuestContext *regs, KernelHoldWait *wait);

// rt_sigreturn: the registers as the signal frame at the stack pointer saved them, with the mask
// and alternate stack it saved. Returns what the interrupted code's result register held.
int64_t kernel_sigreturn(KernelTask *task);
// IA-32's sigreturn (GuestAbi.signal_frame_pop_legacy): the same from a frame without SA_SIGINFO.
int64_t kernel_sigreturn_legacy(KernelTask *task);
// sigaltstack(ss, old_ss).
int64_t kernel_sigaltstack(KernelTask *task, uint64_t ss, uint64_t old_ss);
// rt_sigsuspend(mask, sigsetsize): waits with `mask` until a signal is deliverable.
int64_t kernel_sigsuspend(KernelTask *task, uint64_t mask, uint64_t sigsetsize);
int64_t kernel_sigsuspend_mask(KernelTask *task, uint64_t mask);
// pause: waits with the thread's own mask.
int64_t kernel_pause(KernelTask *task);
// rt_sigpending(set, sigsetsize).
int64_t kernel_sigpending(KernelTask *task, uint64_t set, uint64_t sigsetsize);
// rt_sigtimedwait(set, info, timeout, sigsetsize): takes a pending signal in `set`, waiting for
// one until `timeout` (a struct timespec; 0 for no limit) passes.
int64_t kernel_sigtimedwait(KernelTask *task, uint64_t set, uint64_t info, uint64_t timeout, uint64_t sigsetsize);

// kill, tkill, tgkill, rt_sigqueueinfo and rt_tgsigqueueinfo: signals the guest sends, which go
// through the process table (kernel_process_signal), this process's included.
int64_t kernel_kill(KernelTask *task, int64_t pid, uint64_t signal);
int64_t kernel_tkill(KernelTask *task, int64_t tid, uint64_t signal);
int64_t kernel_tgkill(KernelTask *task, int64_t tgid, int64_t tid, uint64_t signal);
int64_t kernel_rt_sigqueueinfo(KernelTask *task, int64_t tgid, uint64_t signal, uint64_t info);
int64_t kernel_rt_tgsigqueueinfo(KernelTask *task, int64_t tgid, int64_t tid, uint64_t signal, uint64_t info);

// pidfd_send_signal's signal (core/task/pidfd.h) to process or thread `pid` (canonical, visible to
// the caller): to that thread, to its process, or to its process's group, with the siginfo at
// `info` (rt_sigqueueinfo's rules, and its si_signo must be `signal`), or kill's when 0.
typedef enum { KERNEL_SIGNAL_TO_THREAD, KERNEL_SIGNAL_TO_PROCESS, KERNEL_SIGNAL_TO_GROUP } KernelSignalScope;
int64_t kernel_signal_pid(KernelTask *task, int32_t pid, KernelSignalScope scope, uint64_t signal, uint64_t info);

#endif
