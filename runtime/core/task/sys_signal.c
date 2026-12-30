#include "core/task/sys_signal.h"
#include "core/task/clock.h"
#include "core/syscall_compat.h"
#include "core/sched/sched.h"
#include "core/task/observe.h"
#include "core/task/ptrace.h"
#include "core/task/remote.h"
#include "core/task/timer.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/task/sys_process.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/signalfd.h"
#include "core/task/syscall_user_dispatch.h"
#include "core/personality.h"
#include "core/task/vfork.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/fs/isa_dev.h"
#include "abi/guest_abi.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIG_BLOCK_, SIG_UNBLOCK_, SIG_SETMASK_ };
enum { SIGBUS_ = 7, SIGSEGV_ = 11, SIGPIPE_ = 13, SIGCHLD_ = 17, SIGCONT_ = 18, SIGTSTP_ = 20, SIGTTIN_ = 21,
       SIGTTOU_ = 22, SIGURG_ = 23, SIGWINCH_ = 28 };
enum { SS_AUTODISARM_ = (int32_t)(1u << 31) };

static uint64_t signal_bit(int signal) { return UINT64_C(1) << (signal - 1); }

// The signals whose default action is to do nothing.
static int ignored_by_default(int signal) {
    return signal == SIGCHLD_ || signal == SIGCONT_ || signal == SIGURG_ || signal == SIGWINCH_;
}

// All members run under the same address-space locks. Each has its own pending signals
// and its own atomic handler cache, which the host can read without those locks.
typedef struct KernelSignalDispositions {
    LinuxSigAction actions[64];
    KernelProcess *members;
} KernelSignalDispositions;

const LinuxSigAction *kernel_signal_action(const KernelProcess *process, int signal) {
    const KernelSignalDispositions *shared = process->shared_dispositions;
    const LinuxSigAction *actions = shared ? shared->actions : process->actions;
    return &actions[signal - 1];
}

void kernel_signal_copy_actions(const KernelProcess *process, LinuxSigAction actions[64]) {
    memcpy(actions, kernel_signal_action(process, 1), sizeof(process->actions));
}

static void store_private_action(LinuxSigAction *slot, LinuxSigAction action) {
    slot->flags = action.flags;
    slot->mask = action.mask;
    slot->restorer = action.restorer;
    __atomic_store_n(&slot->handler, action.handler, __ATOMIC_RELEASE);
}

void kernel_signal_clear_actions(LinuxSigAction actions[64]) {
    for (int index = 0; index < 64; ++index) {
        uint64_t handler = actions[index].handler == KERNEL_SIG_IGN ? KERNEL_SIG_IGN : KERNEL_SIG_DFL;
        store_private_action(&actions[index], (LinuxSigAction){.handler = handler});
    }
}

void kernel_signal_inherit_actions(KernelProcess *process, const KernelProcess *parent) {
    const LinuxSigAction *actions = kernel_signal_action(parent, 1);
    for (int index = 0; index < 64; ++index)
        store_private_action(&process->actions[index], actions[index]);
}

int kernel_signal_share_actions(KernelProcess *parent, KernelProcess *child) {
    KernelSignalDispositions *shared = parent->shared_dispositions;
    if (!shared) {
        shared = calloc(1, sizeof(*shared));
        if (!shared) return -LINUX_ENOMEM;
        kernel_signal_copy_actions(parent, shared->actions);
        shared->members = parent;
        parent->shared_dispositions = shared;
    }
    kernel_signal_inherit_actions(child, parent);
    child->disposition_next = shared->members;
    shared->members = child;
    child->shared_dispositions = shared;
    return 0;
}

static void make_dispositions_private(KernelProcess *process, const KernelSignalDispositions *shared) {
    process->disposition_next = NULL;
    for (int index = 0; index < 64; ++index)
        store_private_action(&process->actions[index], shared->actions[index]);
    process->shared_dispositions = NULL;
}

void kernel_signal_unshare_actions(KernelProcess *process) {
    KernelSignalDispositions *shared = process->shared_dispositions;
    if (!shared) return;
    KernelProcess **member = &shared->members;
    while (*member != process) member = &(*member)->disposition_next;
    *member = process->disposition_next;
    make_dispositions_private(process, shared);
    if (shared->members && shared->members->disposition_next) return;
    if (shared->members) make_dispositions_private(shared->members, shared);
    free(shared);
}

// ---- What the host catches ----------------------------------------------------------------------
//
// The host catches every signal the guest does not ignore, the ones with a default action
// included: the kernel decides what they do when they arrive (kernel_signal_post). It may drop
// one the guest ignores, but not while a thread blocks it: Linux keeps that pending (sig_ignored),
// for sigtimedwait, a signalfd or a handler set before it is unblocked. KernelProcess.ignored is
// the ignored set and KernelProcess.ignored_caught the part of it the host catches all the same.
// A thread that blocks an ignored signal the host drops has it caught (kernel_signal_swap_mask:
// nothing more on the hot path than a sequentially consistent store of the mask); a change of the
// disposition looks at every thread's mask again (route). Under routes_lock, so that the host is
// told in the order the decisions are made.

static void lock_routes(KernelProcess *process) {
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak(&process->routes_lock, &idle, 1)) idle = 0;
}

static void unlock_routes(KernelProcess *process) { atomic_store(&process->routes_lock, 0); }

static void tell_host(const KernelProcess *process, int signal, HostSignalRoute how) {
    const Host *host = process->host;
    if (host && host->proc && host->proc->route_signal) host->proc->route_signal(signal, how);
}

// The signals a thread of the process blocks, as far as the host lists them (KernelProcess.tasks).
static uint64_t blocked_by_any(const KernelProcess *process) {
    uint64_t blocked = 0;
    for (const KernelTask *task = process->tasks; task; task = task->next_task) blocked |= task->signal_mask;
    return blocked;
}

// Tells the host what to do with `signal` after its disposition changed. Under the SIGNAL class's
// locks, which keep the thread list.
static void route(KernelProcess *process, int signal) {
    uint64_t bit = signal_bit(signal);
    int ignored = kernel_signal_action(process, signal)->handler == KERNEL_SIG_IGN;
    lock_routes(process);
    if (ignored) atomic_fetch_or(&process->ignored, bit);
    else atomic_fetch_and(&process->ignored, ~bit);
    // A thread that blocks it after this finds it ignored (kernel_signal_swap_mask); one that
    // blocked it before is in its mask here: the change of `ignored`, the stores of the masks and
    // the loads of each are all sequentially consistent, so one of the two sees the other.
    uint64_t caught = atomic_load(&process->ignored_caught);
    // Without a thread list, a thread's own mask has it caught until the next disposition.
    if (!ignored || (process->tasks && !(blocked_by_any(process) & bit))) caught &= ~bit;
    else if (process->tasks) caught |= bit;
    atomic_store(&process->ignored_caught, caught);
    // A host that leaves stops to the kernel catches SIGCONT, which continues a stopped process
    // whatever its disposition ("Stops").
    int always = signal == SIGCONT_ && process->host && process->host->proc && process->host->proc->job_stopped;
    // Two processes in one host process (a vfork child on a thread of its parent: core/task/vfork.h):
    // the host catches what either may take, and each process's own dispositions decide.
    int shared = process->vfork_children || process->shared_locks;
    tell_host(process, signal, ignored && !(caught & bit) && !always && !shared ? HOST_SIGNAL_IGNORE : HOST_SIGNAL_CATCH);
    unlock_routes(process);
}

// The thread began to block `added`: the ignored ones among them the host drops it now catches.
static void catch_blocked(KernelProcess *process, uint64_t added) {
    // The mask was stored sequentially consistent: route sees it, or this sees the signal ignored.
    if (!(added & atomic_load(&process->ignored) & ~atomic_load(&process->ignored_caught))) return;
    lock_routes(process);
    uint64_t newly = added & atomic_load(&process->ignored) & ~atomic_load(&process->ignored_caught);
    atomic_fetch_or(&process->ignored_caught, newly);
    for (int signal = 1; signal <= 64; ++signal)
        if (newly & signal_bit(signal)) tell_host(process, signal, HOST_SIGNAL_CATCH);
    unlock_routes(process);
}

void kernel_signal_route_all(KernelProcess *process) {
    for (int signal = 1; signal <= 64; ++signal)
        if (signal != KERNEL_SIGKILL && signal != KERNEL_SIGSTOP) route(process, signal);
}

static void disposition_changed(KernelProcess *process, int signal, LinuxSigAction action) {
    kernel_ptable_caught_signal(kernel_process_table(process), process->pid, signal,
                                action.handler != KERNEL_SIG_DFL && action.handler != KERNEL_SIG_IGN);
    if (signal == SIGCHLD_) kernel_process_sigchld_changed(process);
    route(process, signal);
}

static void set_action(KernelProcess *process, int signal, LinuxSigAction action) {
    KernelSignalDispositions *shared = process->shared_dispositions;
    int index = signal - 1;
    if (!shared) {
        store_private_action(&process->actions[index], action);
        disposition_changed(process, signal, action);
        return;
    }
    shared->actions[index] = action;
    for (KernelProcess *member = shared->members; member; member = member->disposition_next) {
        __atomic_store_n(&member->actions[index].handler, action.handler, __ATOMIC_RELEASE);
        disposition_changed(member, signal, action);
    }
}

void kernel_signal_default_mask(KernelTask *task, uint64_t mask) {
    mask &= ~KERNEL_SIGNAL_UNBLOCKABLE;
    while (mask) {
        int signal = __builtin_ctzll(mask) + 1;
        set_action(task->process, signal, (LinuxSigAction){0});
        mask &= mask - 1;
    }
}

int kernel_signal_set_action(KernelProcess *process, int signal, LinuxSigAction update) {
    if (signal < 1 || signal > 64 || signal == KERNEL_SIGKILL || signal == KERNEL_SIGSTOP) return -LINUX_EINVAL;
    update.mask &= ~KERNEL_SIGNAL_UNBLOCKABLE;
    set_action(process, signal, update);
    return 0;
}

int64_t kernel_sigaction(KernelTask *task, uint64_t signal, uint64_t act, uint64_t oldact, uint64_t sigsetsize) {
    const GuestMemory *memory = task->process->memory;
    if (sigsetsize != sizeof(uint64_t) || signal < 1 || signal > 64) return -LINUX_EINVAL;
    if (act && (signal == KERNEL_SIGKILL || signal == KERNEL_SIGSTOP)) return -LINUX_EINVAL;
    const LinuxSigAction *action = kernel_signal_action(task->process, (int)signal);
    LinuxSigAction update;
    if (act && guest_copy_in(memory, act, &update, sizeof(update))) return -LINUX_EFAULT;
    if (oldact && guest_copy_out(memory, oldact, action, sizeof(*action))) return -LINUX_EFAULT;
    if (act) {
        update.mask &= ~KERNEL_SIGNAL_UNBLOCKABLE;
        set_action(task->process, (int)signal, update);
    }
    return 0;
}

int64_t kernel_sigprocmask(KernelTask *task, uint64_t how, uint64_t set, uint64_t oldset, uint64_t sigsetsize) {
    const GuestMemory *memory = task->process->memory;
    if (sigsetsize != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t previous = task->signal_mask, change = 0;
    if (set) {
        if (how > SIG_SETMASK_) return -LINUX_EINVAL;
        if (guest_copy_in(memory, set, &change, sizeof(change))) return -LINUX_EFAULT;
    }
    if (oldset && guest_copy_out(memory, oldset, &previous, sizeof(previous))) return -LINUX_EFAULT;
    if (set)
        kernel_signal_swap_mask(task, how == SIG_BLOCK_ ? previous | change :
                                      how == SIG_UNBLOCK_ ? previous & ~change : change);
    return 0;
}

uint64_t kernel_signal_swap_mask(KernelTask *task, uint64_t mask) {
    uint64_t previous = task->signal_mask;
    task->signal_mask = mask & ~KERNEL_SIGNAL_UNBLOCKABLE;
    uint64_t added = task->signal_mask & ~previous;
    if (added) catch_blocked(task->process, added);
    // What it let in may be pending: its call's return looks (KERNEL_EXIT_SIGNAL).
    if (previous & ~task->signal_mask) kernel_observe_exit(task, KERNEL_EXIT_SIGNAL);
    return previous;
}

void kernel_signal_on_exec(KernelTask *task) {
    KernelProcess *process = task->process;
    kernel_timers_on_exec(process); // the POSIX timers, whose signals the new program has no use for
    kernel_signal_unshare_actions(process);
    for (int signal = 1; signal <= 64; ++signal) {
        LinuxSigAction *action = &process->actions[signal - 1];
        if (action->handler == KERNEL_SIG_IGN) continue;
        int handled = action->handler != KERNEL_SIG_DFL;
        int auto_reap = signal == SIGCHLD_ && (action->flags & LINUX_SA_NOCLDWAIT);
        if (handled || auto_reap) set_action(process, signal, (LinuxSigAction){0});
        else store_private_action(action, (LinuxSigAction){0});
    }
    kernel_process_sigchld_changed(process);
    task->altstack = (LinuxStackT){0};
    task->has_saved_mask = 0;
    kernel_syscall_user_dispatch_reset(task); // the new image starts with no dispatcher armed
}

void kernel_signal_on_fork(KernelTask *task, uint64_t flags) {
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) {
        kernel_signal_unshare_actions(task->process);
        kernel_signal_clear_actions(task->process->actions);
    }
    atomic_store(&task->process->routes_lock, 0);
    kernel_cpu_forked(task->process); // its CPU time starts at none
    kernel_signalfd_forked();
    kernel_timers_forked(task->process); // a fork child has none of its parent's timers
    kernel_signal_queue_clear(&task->pending);
    kernel_signal_queue_clear(&task->process->shared_pending);
    atomic_store(&task->process->job_stop, 0u);
    atomic_store(&task->process->job_continued, 0u);
    atomic_store(&task->process->stop_reported, 0u);
    kernel_syscall_user_dispatch_reset(task); // a fork child inherits no armed dispatcher
}

// ---- Pending signals ----------------------------------------------------------------------------

// Whether core/ has what signal delivery needs; the worker's operations answer the system calls
// otherwise.
static int delivers(const KernelProcess *process) {
    return process->abi && process->host && process->host->thread && process->host->proc;
}

int kernel_signal_delivers(const KernelProcess *process) { return delivers(process); }

void kernel_signal_wait_mask_begin(KernelTask *task, uint64_t mask) {
    // A call that parked and runs again (core/event/park.h) has the thread's own saved already.
    if (task->has_saved_mask) {
        kernel_signal_swap_mask(task, mask);
        return;
    }
    task->saved_mask = kernel_signal_swap_mask(task, mask);
    task->has_saved_mask = 1;
    kernel_observe_exit(task, KERNEL_EXIT_STATE); // the mask comes back as the call returns
}

void kernel_signal_wait_mask_end(KernelTask *task, int64_t result) {
    if (!task->has_saved_mask) return;
    // A parked call waits with the mask it took, and ends it when it runs again.
    if (result == KERNEL_PARK) return;
    // Without delivery (no host signals, or no registers) nothing would give it back later.
    if (result == -LINUX_EINTR && task->regs && delivers(task->process)) return;
    kernel_signal_swap_mask(task, task->saved_mask);
    task->has_saved_mask = 0;
}

// The signals whose default action stops the process.
static int stops_by_default(int signal) {
    return signal == KERNEL_SIGSTOP || signal == SIGTSTP_ || signal == SIGTTIN_ || signal == SIGTTOU_;
}

// The host carries out the default action of `signal`, which ends the process unless it stops it.
// One that ends it releases the robust futexes of all its threads first, which only this process
// can read (kernel_process_robust_exit): this may run in the host's signal handler. A vfork child
// that it ends ends alone, as its thread delivers the signal (arrives leaves it pending there): the
// host ends it as it would an exit, and the thread goes on as the parent (core/task/vfork.h).
static int group_exiting(const KernelProcess *process) {
    return atomic_load_explicit(&process->group_exit, memory_order_acquire);
}

void kernel_process_group_exit(KernelProcess *process) {
    atomic_store_explicit(&process->group_exit, 1, memory_order_release);
}

static void default_action(KernelProcess *process, int signal) {
    if (ignored_by_default(signal) || group_exiting(process)) return;
    // As strace's "+++ killed by", whichever calls are traced: nothing else says why the process is gone.
    if (!stops_by_default(signal) && linux_trace_mask()) {
        char line[96];
        snprintf(line, sizeof line, "[trace:sig %d] signal %d ends process %d\n",
                 kernel_current ? (int)kernel_current->tid : 0, signal, (int)process->pid);
        fputs(line, stderr);
    }
    if (!stops_by_default(signal)) kernel_process_robust_exit(process);
    if (!stops_by_default(signal) && kernel_vfork_active(process)) kernel_vfork_kill(process, signal);
    else if (stops_by_default(signal) || !process->host->proc->end_alone || !process->host->proc->end_alone(process, signal)) {
        // The kernel's verdict before the host's act, which may not be a death by the signal
        // (kernel_ptable_dying).
        KernelProcessTable *table = stops_by_default(signal) ? NULL : kernel_process_table(process);
        if (table) kernel_ptable_dying(table, process->pid, signal);
        process->host->proc->default_action(signal);
    }
}

void kernel_process_end_request(KernelProcess *process, int32_t status) {
    uint32_t none = 0;
    if (!atomic_compare_exchange_strong(&process->end_status, &none, (uint32_t)status | KERNEL_PROCESS_END_SET))
        return;
    if (process->instance && process->instance->wake) kernel_wake_ring_self(process->instance->wake);
}

int32_t kernel_process_ending(const KernelProcess *process) {
    uint32_t status = atomic_load(&process->end_status);
    return status & KERNEL_PROCESS_END_SET ? (int32_t)(status & ~(uint32_t)KERNEL_PROCESS_END_SET) : -1;
}

void kernel_signal_fatal(KernelProcess *process, int signal) {
    default_action(process, signal);
}

// The thread is to look at its signals: at its next system call's return (KERNEL_EXIT_SIGNAL), and
// now if it runs guest code or sleeps in the host (HostThread.interrupt). Async-signal-safe.
static void interrupt(KernelProcess *process, KernelTask *task) {
    if (!task) return;
    kernel_observe_exit(task, KERNEL_EXIT_SIGNAL);
    const Host *host = process->host;
    if (host && host->thread && host->thread->interrupt) host->thread->interrupt(task);
}

// The signals pending threads wait for changed: they wake and look again.
static void signals_changed(KernelProcess *process) {
    atomic_fetch_add_explicit(&process->signal_events, 1, memory_order_release);
    KernelSched *sched = process->mn_sched ? process->mn_sched : process->sched;
    if (sched) kernel_sched_signal_changed(sched, process);
    if (process->host && process->host->thread) process->host->thread->signal_posted(process);
}

void kernel_process_end_apply(KernelProcess *process) {
    if (kernel_process_ending(process) < 0 || process->end_applied) return;
    process->end_applied = 1;
    const LinuxSignalfdSiginfo kill = {.ssi_signo = KERNEL_SIGKILL};
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        if (!task->exiting) {
            __atomic_store_n(&task->exiting, 1, __ATOMIC_RELEASE);
            kernel_signal_queue_post(&task->pending, &kill);
        }
        interrupt(process, task);
        kernel_ptrace_end(task); // a stop for its tracer it sleeps in ends
    }
    signals_changed(process);
    kernel_signal_stop_woken(process);
}

// ---- Stops --------------------------------------------------------------------------------------
//
// On a host with HostProc.job_stopped, a stop is the kernel's, never the host's: a host stop lands
// on whatever instruction the worker is at, inside the process table's lock or a system call's
// locks too, and every other process of the instance would wait on them until it is continued,
// which it may never be (the process that would send SIGCONT waits on the same lock). So a stop
// signal with its default action stays pending as it arrives (arrives), even in a host signal
// handler, and the thread that takes it at a safe point (deliver) stops the process: it
// interrupts the other threads, which count as having a signal to take
// (kernel_signal_deliverable) as in a snapshot's freeze, and every thread parks where it next
// reaches the kernel (kernel_signal_park), its locks let go of while it waits. The stop is
// reported to the process table (the parent's WUNTRACED wait and SIGCHLD, /proc's state T) and
// the host once the last thread has parked (report_stopped), as Linux's group stop completes when
// its last thread stops; until then the parked threads interrupt the others again every 10 ms,
// since a thread may not see an interrupt that comes just before its host call begins to sleep.
// SIGCONT, which may arrive in a host signal handler, only clears the stop (continue_process); a
// parked thread reports the continue as it wakes, if the stop was reported. As Linux's
// prepare_signal, a SIGCONT discards a stop signal sent before it that is still pending
// (stale_stop), and a stop signal a SIGCONT sent before it, once that has continued the process:
// its handler does not run (stale_continue). Between processes, the process table's queue keeps
// the order they were sent in (kernel_ptable_queue_signal).

// A thread may not see an interrupt that comes before its host call starts to sleep: the ones
// still running are interrupted again after this long, while others wait for them to stop.
enum { KICK_AGAIN_NS = 10 * 1000 * 1000 };

static int parks_stops(const KernelProcess *process) {
    return delivers(process) && process->host->proc->job_stopped;
}

static int stop_index(int signal) { return signal == KERNEL_SIGSTOP ? 0 : signal - SIGTSTP_ + 1; }

// Whether the process is to park: stopped, or freezing for a snapshot.
static int held(const KernelProcess *process) {
    return atomic_load_explicit(&process->freezing, memory_order_acquire) ||
           atomic_load_explicit(&process->job_stop, memory_order_acquire);
}

// A SIGCONT arrived: the stop, if any, is over. Async-signal-safe.
static void continue_process(KernelProcess *process) {
    atomic_fetch_add_explicit(&process->continues, 1u, memory_order_acq_rel);
    if (atomic_exchange_explicit(&process->job_stop, 0u, memory_order_acq_rel))
        atomic_store_explicit(&process->job_continued, 1u, memory_order_release);
}

// Whether a SIGCONT came after the stop signal `signal` was sent.
static int stale_stop(const KernelProcess *process, int signal) {
    return atomic_load_explicit(&process->stop_sent[stop_index(signal)], memory_order_acquire) !=
           atomic_load_explicit(&process->continues, memory_order_acquire);
}

// Whether a stop signal came after the SIGCONT pending was sent. It continued the process as it
// arrived; Linux's prepare_signal discards it from the pending ones as the stop is sent, so its
// handler does not run.
static int stale_continue(const KernelProcess *process) {
    return atomic_load_explicit(&process->continue_sent, memory_order_acquire) !=
           atomic_load_explicit(&process->stops, memory_order_acquire);
}

// Interrupts the threads of the process but `task` that have not parked yet.
static void interrupt_running(KernelProcess *process, const KernelTask *task) {
    for (KernelTask *other = process->tasks; other; other = other->next_task)
        if (other != task && !other->parked && !other->exiting) interrupt(process, other);
}

// `task` took the stop signal `signal`, with its default action: the process stops, as each of
// its threads parks. Under the SIGNAL class's locks, which keep the thread list.
static void stop_process(KernelTask *task, int signal) {
    KernelProcess *process = task->process;
    if (atomic_exchange_explicit(&process->job_stop, (uint32_t)signal, memory_order_acq_rel)) return;
    interrupt_running(process, task);
}

// A continue not yet reported is, when the stop it ends was: to the table (the parent's
// WCONTINUED wait, its SIGCHLD) and the host.
static void report_continued(KernelProcess *process) {
    if (!atomic_load_explicit(&process->job_continued, memory_order_acquire) ||
        !atomic_exchange_explicit(&process->job_continued, 0u, memory_order_acq_rel))
        return;
    if (!atomic_exchange_explicit(&process->stop_reported, 0u, memory_order_acq_rel)) return;
    KernelProcessTable *table = kernel_process_table(process);
    if (table) kernel_ptable_stopped(table, process->pid, 0);
    process->host->proc->job_stopped(process, 0);
}

// The process's stop, once every one of its threads has parked (or is ending): reported to the
// table and the host. 1 when there is nothing left to wait for: no stop, or one reported. Under
// the SIGNAL class's locks, which keep the thread list.
static int report_stopped(KernelProcess *process) {
    report_continued(process); // a continue that came before this stop
    uint32_t signal = atomic_load_explicit(&process->job_stop, memory_order_acquire);
    if (!signal || atomic_load_explicit(&process->stop_reported, memory_order_acquire)) return 1;
    for (const KernelTask *other = process->tasks; other; other = other->next_task)
        if (!other->parked && !other->exiting) return 0;
    atomic_store_explicit(&process->stop_reported, signal, memory_order_release);
    KernelProcessTable *table = kernel_process_table(process);
    if (table) kernel_ptable_stopped(table, process->pid, (int)signal);
    process->host->proc->job_stopped(process, (int)signal);
    return 1;
}

// What a signal does as it arrives, as Linux decides when it is sent (sig_ignored,
// complete_signal): one the receiving thread blocks waits, whatever its disposition, for the
// thread may take it with sigtimedwait or unblock it once its handler is back; an ignored one is
// dropped; one whose default action ends or stops the process does so at once. Whatever is left
// waits to be delivered. 1 when the signal is to be pending.
static int arrives(KernelProcess *process, uint64_t mask, int signal, int traced) {
    if (group_exiting(process)) return 0; // an exiting process takes none
    if (!delivers(process) || (mask & signal_bit(signal))) return 1;
    // A traced thread stops for its tracer with any signal but SIGKILL first, ignored or not
    // (Linux's sig_ignored and the ptrace check of sig_task_ignored).
    if (traced && signal != KERNEL_SIGKILL) return 1;
    uint64_t handler = __atomic_load_n(&process->actions[signal - 1].handler, __ATOMIC_ACQUIRE);
    if (handler == KERNEL_SIG_IGN) return 0;
    if (handler != KERNEL_SIG_DFL) return 1;
    // A stop waits for a safe point ("Stops"), and so does the end of a vfork child, which only
    // its thread carries out (default_action).
    if (stops_by_default(signal) ? parks_stops(process) : kernel_vfork_active(process)) return 1;
    default_action(process, signal);
    return 0;
}

int kernel_signal_post(KernelProcess *process, KernelTask *task, HostSignalTarget to, const LinuxSignalfdSiginfo *info) {
    int signal = (int)info->ssi_signo;
    if (signal < 1 || signal > 64) return 0;
    const KernelPersonality *personality = __atomic_load_n(&process->personality, __ATOMIC_ACQUIRE);
    if (personality) personality->signal_posting(process, signal);
    if (task && to == HOST_SIGNAL_THREAD && task->process != process) {
        // For the thread as `process`'s while it runs a vfork child of it: the signal waits until
        // the thread is back (core/task/vfork.h), whatever its disposition, as Linux's parent thread
        // waits in vfork.
        KernelSignalQueue *queue = kernel_vfork_thread_pending(task, process);
        int posted = queue ? kernel_signal_queue_post(queue, info) : 0;
        return posted < 0 && info->ssi_code != LINUX_SI_USER ? -LINUX_EAGAIN : 0;
    }
    if (parks_stops(process)) {
        if (signal == SIGCONT_) {
            continue_process(process);
            atomic_store_explicit(&process->continue_sent, atomic_load_explicit(&process->stops, memory_order_acquire),
                                  memory_order_release);
            signals_changed(process); // the parked threads wake
        } else if (stops_by_default(signal)) {
            atomic_fetch_add_explicit(&process->stops, 1u, memory_order_acq_rel);
            atomic_store_explicit(&process->stop_sent[stop_index(signal)],
                                  atomic_load_explicit(&process->continues, memory_order_acquire),
                                  memory_order_release);
        }
    }
    uint64_t mask = task ? kernel_vfork_thread_mask(task, process) : 0;
    if (!arrives(process, mask, signal, task && task->process == process && kernel_ptrace_traced(task))) return 0;
    int to_thread = task && to == HOST_SIGNAL_THREAD;
    KernelSignalQueue *queue = to_thread ? &task->pending : &process->shared_pending;
    int posted = kernel_signal_queue_post(queue, info);
    // With no room for its siginfo, kill's signal is still pending: one of its number is (Linux
    // loses the info); a queued one fails.
    if (posted < 0) return info->ssi_code == LINUX_SI_USER ? 0 : -LINUX_EAGAIN;
    if (posted) {
        signals_changed(process);
        // The receiving thread takes it; when it blocks a process-directed one, it passes it on
        // (forward) once it is interrupted. A thread-directed one it blocks waits for it.
        int blocked = !task || (mask & signal_bit(signal));
        if (!to_thread && blocked) atomic_store_explicit(&process->forward_signals, 1, memory_order_release);
        if (task && task->process == process && (!to_thread || !blocked)) interrupt(process, task);
        // No thread was chosen: whichever returns next looks (and passes it on, forward).
        else if (!task) atomic_fetch_or_explicit(&process->exit_work, KERNEL_EXIT_SIGNAL, memory_order_release);
    }
    return 0;
}

// Whether `task` fits a child's signal: with a handler, it does not block it; with the default
// action (which drops SIGCHLD unless blocked), it blocks it.
static int takes_child_signal(const KernelTask *task, int signal, int by_default) {
    return !task->exiting && ((task->signal_mask & signal_bit(signal)) != 0) == by_default;
}

void kernel_signal_post_child(KernelProcess *process, KernelTask *fallback, const LinuxSignalfdSiginfo *info) {
    int signal = (int)info->ssi_signo;
    if (signal < 1 || signal > 64) return;
    uint64_t handler = kernel_signal_action(process, signal)->handler;
    if (handler == KERNEL_SIG_IGN) return;
    int by_default = handler == KERNEL_SIG_DFL;
    // As complete_signal: the thread it is for (a wait's, which then sees it pending before it
    // returns the child), when that one fits; then the first that does; then any.
    KernelTask *receiver = fallback && takes_child_signal(fallback, signal, by_default) ? fallback : NULL;
    for (KernelTask *task = process->tasks; task && !receiver; task = task->next_task)
        if (takes_child_signal(task, signal, by_default)) receiver = task;
    if (!receiver) receiver = fallback;
    for (KernelTask *task = process->tasks; task && !receiver; task = task->next_task)
        if (!task->exiting) receiver = task;
    kernel_signal_post(process, receiver, HOST_SIGNAL_PROCESS, info);
    kernel_signalfd_wake(process);
}

int kernel_signal_receive_children(KernelProcessTable *table, KernelProcess *process, KernelTask *fallback) {
    LinuxSignalfdSiginfo info;
    int32_t thread = 0;
    if (!table || !kernel_ptable_take_child_signal(table, process->pid, &info, &thread)) return 0;
    // For the child's parent thread while it is one of the process's.
    KernelTask *receiver = fallback;
    for (KernelTask *task = process->tasks; task; task = task->next_task)
        if (task->tid == thread && !task->exiting) receiver = task;
    kernel_signal_post_child(process, receiver, &info);
    return 1;
}

// The thread `tid` of `process`, also while it runs a vfork child (then its task's process is the
// child's), or NULL when it is not there.
static KernelTask *thread_of(KernelProcess *process, int32_t tid) {
    for (KernelTask *task = process->tasks; task; task = task->next_task)
        if (task->tid == tid) return task;
    for (KernelProcess *child = process->vfork_first; child; child = child->vfork_next)
        if (kernel_vfork_parent_tid(child) == tid) return child->tasks;
    return NULL;
}

KernelTask *kernel_signal_thread(KernelProcess *process, int32_t tid) { return thread_of(process, tid); }

void kernel_signal_status(const KernelTask *task, KernelSignalStatus *out) {
    *out = (KernelSignalStatus){0};
    const KernelProcess *owner = task->process; // a vfork child's thread is its own process's
    out->pending = kernel_signal_queue_pending(&task->pending);
    out->shared = kernel_signal_queue_pending(&owner->shared_pending);
    out->blocked = atomic_load(&task->signal_mask);
    out->queued = kernel_signal_queue_count(&task->pending) + kernel_signal_queue_count(&owner->shared_pending);
    // As Linux's collect_sigign_sigcatch.
    for (int signal = 1; signal <= 64; ++signal) {
        uint64_t handler = __atomic_load_n(&kernel_signal_action(owner, signal)->handler, __ATOMIC_ACQUIRE);
        if (handler == KERNEL_SIG_IGN) out->ignored |= signal_bit(signal);
        else if (handler != KERNEL_SIG_DFL) out->caught |= signal_bit(signal);
    }
}

int kernel_signal_trap(KernelProcess *process, int32_t tid) {
    KernelTask *task = thread_of(process, tid);
    if (!task) return -LINUX_ESRCH;
    atomic_store_explicit(&task->trapped, 1u, memory_order_release);
    interrupt(process, task);
    signals_changed(process);
    return 0;
}

// The thread a process-directed `signal` goes to: one that does not block it, else any.
KernelTask *kernel_signal_receiver(KernelProcess *process, int signal) {
    KernelTask *any = NULL, *first = NULL;
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        if (task->exiting) continue;
        if (!any) any = task;
        if (task->signal_mask & signal_bit(signal)) continue;
        // As Linux's complete_signal: the process's own thread (the one its pid names) first.
        if (task->tid == process->pid) return task;
        if (!first) first = task;
    }
    return first ? first : any;
}

static KernelTask *receiver_of(KernelProcess *process, int signal) { return kernel_signal_receiver(process, signal); }

void kernel_signal_retarget(KernelProcess *process) {
    uint64_t pending = kernel_signal_queue_pending(&process->shared_pending);
    for (KernelTask *task = process->tasks; task && pending; task = task->next_task) {
        uint64_t takes = pending & ~task->signal_mask;
        if (task->exiting || !takes) continue;
        pending &= ~takes;
        interrupt(process, task);
    }
}

static void receive_for(KernelProcessTable *table, KernelProcess *process) {
    int32_t tid;
    LinuxSignalfdSiginfo info;
    while (kernel_ptable_take_signal(table, process->pid, &tid, &info)) {
        KernelTask *task = tid ? thread_of(process, tid) : receiver_of(process, (int)info.ssi_signo);
        // A thread that is gone: as if it had ended after the signal came.
        if (tid && !task) continue;
        kernel_signal_post(process, task, tid ? HOST_SIGNAL_THREAD : HOST_SIGNAL_PROCESS, &info);
        kernel_signalfd_wake(process);
    }
    for (KernelProcess *child = process->vfork_first; child; child = child->vfork_next) receive_for(table, child);
}

// `info` from the host's terminal `terminal` to `process` and the vfork children it runs, each that
// is in the terminal's foreground group.
static void post_terminal(KernelProcess *process, uint32_t terminal, const LinuxSignalfdSiginfo *info) {
    if (kernel_terminal_signal_reaches(process, terminal)) {
        kernel_signal_post(process, receiver_of(process, (int)info->ssi_signo), HOST_SIGNAL_PROCESS, info);
        kernel_signalfd_wake(process);
    }
    for (KernelProcess *child = process->vfork_first; child; child = child->vfork_next)
        post_terminal(child, terminal, info);
}

void kernel_signal_receive(KernelProcessTable *table, KernelProcess *process) {
    uint64_t typed = atomic_load_explicit(&process->terminal_signals, memory_order_acquire)
                         ? atomic_exchange_explicit(&process->terminal_signals, 0, memory_order_acq_rel)
                         : 0;
    uint32_t terminal = atomic_load_explicit(&process->terminal, memory_order_acquire);
    for (int signal = 1; typed; ++signal, typed >>= 1) {
        if (!(typed & 1)) continue;
        LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signal, .ssi_code = LINUX_SI_KERNEL};
        post_terminal(process, terminal, &info);
    }
    if (table) receive_for(table, process);
    kernel_process_end_apply(process); // an end asked for in a host signal handler, or just now
}

void kernel_signal_from_terminal(KernelProcess *process, uint32_t terminal, int signal) {
    if (signal < 1 || signal > 64) return;
    atomic_store_explicit(&process->terminal, terminal, memory_order_release);
    atomic_fetch_or_explicit(&process->terminal_signals, UINT64_C(1) << (signal - 1), memory_order_acq_rel);
    if (process->instance && process->instance->wake) kernel_wake_ring_self(process->instance->wake);
}

void kernel_signal_relay(void *argument) {
    KernelProcess *process = argument;
    KernelTask relay = {.process = process};
    kernel_lock_acquire(&relay, KSYS_LOCK_SIGNAL);
    kernel_signal_receive(process->instance->processes, process);
    kernel_lock_release(&relay);
    // And reads and writes its memory, and renders its private /proc files, for another process
    // (core/task/remote.h): with the address space, then the file state, then the signal locks,
    // in their order.
    KernelProcessTable *table = process->instance->processes;
    if (!table || !kernel_ptable_remote_waiting(table)) return;
    kernel_lock_acquire(&relay, KSYS_LOCK_MM_READ);
    kernel_lock_acquire(&relay, KSYS_LOCK_PATH);
    kernel_lock_acquire(&relay, KSYS_LOCK_SIGNAL);
    kernel_remote_serve(process, &relay);
    kernel_lock_release(&relay);
}

static int init_ignores_sigpipe(KernelProcess *process) {
    if (process->pid == 1) return kernel_signal_action(process, SIGPIPE_)->handler == KERNEL_SIG_DFL;
    return !kernel_ptable_init_signal_allowed(kernel_process_table(process), process->pid, process->pid, SIGPIPE_);
}

void kernel_signal_broken_pipe(KernelTask *task) {
    if (!task || task->suppress_sigpipe || !task->process || !task->process->host) return;
    // Namespace init may still take a blocked SIGPIPE through sigwait or signalfd.
    if (!(task->signal_mask & signal_bit(SIGPIPE_)) && !kernel_ptrace_traced(task) &&
        init_ignores_sigpipe(task->process)) return;
    LinuxSignalfdSiginfo info = {.ssi_signo = SIGPIPE_, .ssi_code = LINUX_SI_USER,
                                .ssi_pid = (uint32_t)task->process->pid, .ssi_uid = guest_effective_uid()};
    kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &info);
}

uint64_t kernel_signal_deliverable(const KernelTask *task) {
    uint64_t pending = kernel_signal_queue_pending(&task->pending) |
                       kernel_signal_queue_pending(&task->process->shared_pending);
    // A freeze or a stop stops the thread as SIGSTOP would, which no mask blocks
    // (kernel_signal_freeze, "Stops"); so does its tracer's trap (kernel_signal_trap).
    if (held(task->process) || atomic_load_explicit(&task->trapped, memory_order_acquire))
        pending |= signal_bit(KERNEL_SIGSTOP);
    return pending & ~task->signal_mask;
}

int kernel_signal_fatal_pending(const KernelTask *task) {
    uint64_t pending = kernel_signal_queue_pending(&task->pending) |
                       kernel_signal_queue_pending(&task->process->shared_pending);
    return task->exiting || (pending & signal_bit(KERNEL_SIGKILL)) != 0;
}

// The signal in `wanted` the thread takes next: its own before the process's, each the
// lowest-numbered first, as Linux takes them. A POSIX timer's says what its timer missed since; one
// of a setting the timer no longer has is dropped (kernel_timer_taken).
static int take_signal(KernelTask *task, uint64_t wanted, LinuxSignalfdSiginfo *info) {
    for (;;) {
        int signal = kernel_signal_queue_take(&task->pending, wanted, info);
        if (!signal) signal = kernel_signal_queue_take(&task->process->shared_pending, wanted, info);
        if (!signal || kernel_timer_taken(task->process, info)) return signal;
    }
}

// ---- Delivery -----------------------------------------------------------------------------------

static int on_altstack(const KernelTask *task, uint64_t sp) {
    const LinuxStackT *stack = &task->altstack;
    return stack->ss_size && sp > stack->ss_sp && sp - stack->ss_sp <= stack->ss_size; // it grows down
}

int kernel_signal_set_cpu(KernelProcess *process, const GuestCpuModel *model) {
    GuestSignalLayout layout;
    if (model->machine != (uint16_t)process->machine || guest_signal_layout(model, &layout)) return -1;
    process->signal_layout = layout;
    return 0;
}

// The process's frame layout: the default model's until it is shown one (kernel_signal_set_cpu).
static const GuestSignalLayout *signal_layout(KernelProcess *process) {
    if (!process->signal_layout.machine) {
        GuestCpuModel model;
        if (!guest_cpu_model_default(process->machine, &model)) kernel_signal_set_cpu(process, &model);
        // A host that cannot be asked (another architecture's): the architecture's smallest frame.
        if (!process->signal_layout.machine)
            guest_signal_layout(&(GuestCpuModel){.machine = (uint16_t)process->machine}, &process->signal_layout);
    }
    return &process->signal_layout;
}

// Enters the handler of `signal`: its frame on the guest's stack, the handler's mask in force.
// Returns 0, or -EFAULT when the frame does not fit.
static int enter_handler(KernelTask *task, GuestContext *regs, int signal, const LinuxSignalfdSiginfo *info) {
    KernelProcess *process = task->process;
    const LinuxSigAction *action = kernel_signal_action(process, signal);
    KernelSignalDelivery delivery = {
        .signal = signal,
        .action = *action,
        .info = *info,
        .restorer = action->flags & LINUX_SA_RESTORER ? action->restorer
                    : !(action->flags & LINUX_SA_SIGINFO) && process->vdso_sigreturn_legacy ? process->vdso_sigreturn_legacy
                                                                                            : process->vdso_sigreturn,
        .saved_mask = task->has_saved_mask ? task->saved_mask : task->signal_mask,
        .altstack = task->altstack,
        .layout = signal_layout(process),
        .fault_esr = task->fault_esr,
    };
    int on_stack = on_altstack(task, process->abi->stack_pointer(regs));
    if (!task->altstack.ss_size) delivery.altstack.ss_flags = LINUX_SS_DISABLE;
    else if (on_stack) delivery.altstack.ss_flags = LINUX_SS_ONSTACK;
    if ((action->flags & LINUX_SA_ONSTACK) && task->altstack.ss_size && !on_stack)
        delivery.stack = task->altstack.ss_sp + task->altstack.ss_size;
    // The frame must stay on the alternate stack it goes on (or is on already).
    if (delivery.stack || on_stack) delivery.stack_base = task->altstack.ss_sp;
    int error = process->abi->signal_frame_push(process->memory, regs, &delivery);
    if (error) {
        // Why the thread is about to end with SIGSEGV (force_sigsegv), which nothing else says.
        if (linux_trace_mask())
            fprintf(stderr, "[trace:sig %d] no frame for signal %d (error %d, sp %#llx, altstack %#llx+%#llx%s): SIGSEGV\n",
                    task->tid, signal, error, (unsigned long long)process->abi->stack_pointer(regs),
                    (unsigned long long)task->altstack.ss_sp, (unsigned long long)task->altstack.ss_size,
                    delivery.stack || on_stack ? ", on it" : "");
        return error;
    }
    task->call_pc = 0; // the registers are the handler's now, what /proc/ID/syscall shows
    if (delivery.stack && (task->altstack.ss_flags & SS_AUTODISARM_)) task->altstack = (LinuxStackT){0};
    task->has_saved_mask = 0;
    // A call of another instruction set that the signal interrupted returns into this handler's
    // return as the handler's flags say (core/fs/isa_dev.h): the frame is on the thread's own registers.
    if (task->isa) kernel_isa_handler(task, action->flags);
    uint64_t blocked = task->signal_mask | action->mask;
    if (!(action->flags & LINUX_SA_NODEFER)) blocked |= signal_bit(signal);
    kernel_signal_swap_mask(task, blocked);
    // SA_RESETHAND resets only the handler, as Linux's get_signal does: the flags (SA_SIGINFO,
    // SA_RESETHAND itself), the mask and the restorer stay what sigaction reports.
    if (action->flags & LINUX_SA_RESETHAND) {
        LinuxSigAction reset = *action;
        reset.handler = KERNEL_SIG_DFL;
        set_action(process, signal, reset);
    }
    return 0;
}

// Process-directed signals of `process` that arrived at threads blocking them: each goes to one
// thread that does not block it, which is interrupted to take it. The caller delivers its own
// signals first; the thread list is under the SIGNAL class's locks, which it adds to what it
// holds. `task` is a thread of `process`, or the thread a vfork child of it runs on, which the host
// gave a signal of its parent (core/task/vfork.h): that thread takes none of them.
static void forward(KernelTask *task, KernelProcess *process) {
    if (!atomic_load_explicit(&process->forward_signals, memory_order_relaxed) ||
        !atomic_exchange_explicit(&process->forward_signals, 0, memory_order_acq_rel))
        return;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    uint64_t waiting = kernel_signal_queue_pending(&process->shared_pending) &
                       (task->process == process ? task->signal_mask : ~UINT64_C(0));
    for (KernelTask *other = process->tasks; other && waiting; other = other->next_task) {
        if (other == task || other->exiting || !(waiting & ~other->signal_mask)) continue;
        waiting &= other->signal_mask;
        interrupt(process, other);
    }
}

// Delivers what the thread can take now, with `regs` where the guest continues: default actions
// carried out, handlers entered. An `interrupted` call (EINTR) returns into its handler as
// `restart` says, or starts again when none runs. A thread that is to end takes nothing: the host
// ends it. `number` is the system call that returns, NO_SYSCALL out of one. A traced thread stops
// for its tracer before each signal (signal-delivery-stop): delivery returns there, with where it
// goes on in task->trace_stop, and goes on in kernel_signal_hold (deliver_after) once the tracer
// restarts the thread, with `resumed` the signal it passed on (0: none) and *resumed_info its
// siginfo.
enum { NO_SYSCALL = -1 };
static void deliver_after(KernelTask *task, GuestContext *regs, uint64_t number, int interrupted,
                          GuestRestart restart, int resumed, const LinuxSignalfdSiginfo *resumed_info) {
    KernelProcess *process = task->process;
    const GuestAbi *abi = process->abi;
    LinuxSignalfdSiginfo info;
    int signal = resumed;
    if (resumed) info = *resumed_info;
    for (;; signal = 0) {
        if (!signal) {
            if (!(signal = take_signal(task, ~task->signal_mask, &info))) break;
            // A signal may arrive after exit_work()'s initial deliverable check: upgrade to SIGNAL
            // before touching ptrace state, shared_dispositions, or process->tasks.
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            // The tracer passes the signal on, replaces it or suppresses it.
            if (kernel_ptrace_traced(task)) {
                if (kernel_ptrace_stop_signal(task, number == (uint64_t)NO_SYSCALL ? -1 : (int64_t)number, &info)) {
                    task->trace_stop.forced = 0;
                    task->trace_stop.number = number;
                    task->trace_stop.interrupted = interrupted;
                    task->trace_stop.restart = (int)restart;
                    return;
                }
                if (task->exiting) continue;
            }
        } else if (task->exiting) {
            continue;
        } else if (task->signal_mask & signal_bit(signal)) {
            // One the thread now blocks waits, as Linux sends it again.
            kernel_signal_queue_post(&task->pending, &info);
            continue;
        }
        const LinuxSigAction *action = kernel_signal_action(process, signal);
        int stop = stops_by_default(signal) && parks_stops(process);
        if (stop && stale_stop(process, signal)) continue; // a SIGCONT came after it
        if (signal == SIGCONT_ && parks_stops(process) && stale_continue(process)) continue; // a stop came after it
        if (action->handler == KERNEL_SIG_IGN) continue;
        if (action->handler == KERNEL_SIG_DFL) {
            if (signal == SIGPIPE_ && init_ignores_sigpipe(process)) continue;
            if (stop) stop_process(task, signal); // it parks after delivery (kernel_signal_park)
            else default_action(process, signal);
            if (kernel_vfork_killed(process)) return; // a vfork child: the host ends it
            if (kernel_process_ending(process) >= 0) { // the host ends this guest process alone
                kernel_process_end_apply(process);
                return;
            }
            continue;
        }
        if (interrupted) {
            // The handler returns into the call again, or into its EINTR.
            if (restart == GUEST_RESTART_ALWAYS ||
                (restart == GUEST_RESTART_SA_RESTART && (action->flags & LINUX_SA_RESTART)))
                abi->syscall_restart(regs, number);
            interrupted = 0;
        }
        if (enter_handler(task, regs, signal, &info)) {
            // Linux's force_sigsegv: a thread that cannot take a signal ends with SIGSEGV.
            set_action(process, SIGSEGV_, (LinuxSigAction){0});
            default_action(process, SIGSEGV_);
            if (kernel_vfork_killed(process)) return;
            if (kernel_process_ending(process) >= 0) {
                kernel_process_end_apply(process);
                return;
            }
        }
    }
    // No handler ran: the interrupted call starts again, as if nothing had happened.
    if (interrupted) abi->syscall_restart(regs, number);
    if (task->has_saved_mask) {
        kernel_signal_swap_mask(task, task->saved_mask);
        task->has_saved_mask = 0;
    }
    forward(task, process);
    for (KernelProcess *parent = kernel_vfork_parent(process); parent; parent = kernel_vfork_parent(parent))
        forward(task, parent);
}

void kernel_signal_recalc(KernelTask *task) {
    KernelProcess *process = task->process;
    const Host *host = process->host;
    // The interrupt first: one sent for what comes after this is not taken back.
    if (host && host->thread && host->thread->interrupt_seen) host->thread->interrupt_seen(task);
    if (task->block_depth) return; // cannot acquire KSYS_LOCK_SIGNAL while blocked; caller forwards on unblock
    int passing = atomic_load_explicit(&process->forward_signals, memory_order_acquire) != 0;
    for (KernelProcess *parent = kernel_vfork_parent(process); parent && !passing; parent = kernel_vfork_parent(parent))
        passing = atomic_load_explicit(&parent->forward_signals, memory_order_acquire) != 0;
    if (!passing) return;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    forward(task, process);
    for (KernelProcess *parent = kernel_vfork_parent(process); parent; parent = kernel_vfork_parent(parent))
        forward(task, parent);
    kernel_lock_release(task);
}

static void deliver(KernelTask *task, GuestContext *regs, uint64_t number, int interrupted, GuestRestart restart) {
    if (task->exiting || kernel_vfork_killed(task->process)) return;
    deliver_after(task, regs, number, interrupted, restart, 0, NULL);
}

static void force_signal(KernelTask *task, const LinuxSignalfdSiginfo *info);
static void exit_work(KernelTask *task, uint64_t number, int64_t result);

// Whether signals wait in the table for the thread's process (KERNEL_WORK_QUEUED).
static inline uint32_t queued_work(const KernelTask *task) {
    return task->work ? atomic_load_explicit(task->work, memory_order_acquire) & KERNEL_WORK_QUEUED : 0;
}

void kernel_syscall_return(KernelTask *task, GuestContext *regs, int64_t result) {
    const KernelProcess *process = task->process;
    const KernelPersonality *personality = process->personality;
    if (__builtin_expect(personality != NULL, 0) && personality->syscall_return)
        personality->syscall_return(task, regs, result);
    else
        process->abi->syscall_return(regs, result);
}

int kernel_syscall_exit(KernelTask *task, uint64_t number, int64_t result) {
    GuestContext *quiet = task->regs;
    KernelProcess *process = task->process;
    // Nothing to do but return its value (core/task/observe.h): no signal wants the thread, no
    // state of its own waits, and the call was not interrupted (EINTR, ERESTARTNOINTR), which a
    // restart may take back. An engine that gave no registers puts the value into its own.
    if (__builtin_expect(!(atomic_load_explicit(&task->exit_work, memory_order_acquire) |
                           atomic_load_explicit(&process->exit_work, memory_order_acquire) |
                           queued_work(task)),
                         1) &&
        result != -LINUX_EINTR && result != -LINUX_ERESTARTNOINTR && delivers(process)) {
        task->regs = NULL;
        if (quiet) kernel_syscall_return(task, quiet, result);
        return 0;
    }
    // Taken before what the bits stand for is looked at: one added meanwhile stays for the next.
    atomic_exchange_explicit(&task->exit_work, 0, memory_order_seq_cst);
    if (atomic_load_explicit(&process->exit_work, memory_order_relaxed))
        atomic_exchange_explicit(&process->exit_work, 0, memory_order_seq_cst);
    // Signals another process queued for this one in the table (KERNEL_WORK_QUEUED): pending now,
    // as they were when their kill returned, before the call returns what the sender did next. The
    // bit goes first: one queued meanwhile marks it again. The relay may have taken them already.
    if (queued_work(task)) {
        atomic_fetch_and_explicit(task->work, ~(uint32_t)KERNEL_WORK_QUEUED, memory_order_seq_cst);
        KernelProcessTable *table = kernel_process_table(process);
        if (table) {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            kernel_signal_receive(table, process);
        }
    }
    exit_work(task, number, result);
    // A vfork child's thread looks at its parents' signals at each return (deliver, forward).
    if (task->process->vfork) kernel_observe_exit(task, KERNEL_EXIT_STATE);
    return 1;
}

static void exit_work(KernelTask *task, uint64_t number, int64_t result) {
    int no_restart = task->syscall_no_restart;
    task->syscall_no_restart = 0;
    if (task->seccomp_trap.ssi_signo) {
        LinuxSignalfdSiginfo info = task->seccomp_trap;
        task->seccomp_trap.ssi_signo = 0;
        if (task->regs && delivers(task->process)) {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            kernel_syscall_return(task, task->regs, result);
            force_signal(task, &info);
        } else {
            kernel_signal_fatal(task->process, (int)info.ssi_signo);
        }
        return;
    }
    GuestContext *regs = task->regs;
    if (!regs || !delivers(task->process)) return;
    task->regs = NULL;
    const GuestAbi *abi = task->process->abi;
    // Delivery reads and changes the dispositions (SA_RESETHAND), and a tracer's stop answers its
    // requests under them: the call's locks grow to the SIGNAL class for it, and the host lets go
    // of them all after this (kernel_lock_release).
    if (task->trace_stop.before) {
        // A call that did not run (core/task/ptrace.h): it stops for its tracer first, or takes a
        // signal, and then runs again from its instruction.
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (!kernel_ptrace_before_call(task, regs, number)) deliver(task, regs, (uint64_t)NO_SYSCALL, 0, GUEST_RESTART_NEVER);
        return;
    }
    // A 32-bit ABI's call restarts as the native call it runs as (core/syscall_compat.h); IA-32's
    // sigreturn is rt_sigreturn there, which never does.
    uint64_t restart_number = kernel_compat_native_number(abi->machine, number);
    GuestRestart restart = no_restart ? GUEST_RESTART_NEVER : abi->restart_kind(restart_number);
    if (result == -LINUX_ERESTARTNOINTR) {
        // Started again in any case: with a handler after it, or at once (deliver).
        restart = GUEST_RESTART_ALWAYS;
        result = -LINUX_EINTR;
    }
    kernel_syscall_return(task, regs, result);
    int traced = task->trace_stop.in_call || kernel_ptrace_traced(task);
    if (traced || kernel_signal_deliverable(task)) kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    int interrupted = result == -LINUX_EINTR && restart != GUEST_RESTART_NEVER;
    if (traced) {
        // Its tracer's stops come first (an event, the call's exit stop); delivery goes on from
        // them as from here (kernel_ptrace_go_on).
        task->trace_stop.number = number;
        task->trace_stop.interrupted = interrupted;
        task->trace_stop.restart = (int)restart;
        if (kernel_ptrace_after_call(task, regs)) return;
    }
    deliver(task, regs, number, interrupted, restart);
}

void kernel_signal_deliver(KernelTask *task) {
    GuestContext *regs = task->regs;
    if (!regs || !delivers(task->process)) return;
    task->regs = NULL;
    if (kernel_ptrace_traced(task) && kernel_ptrace_outside(task, regs)) return; // an event first
    deliver(task, regs, (uint64_t)NO_SYSCALL, 0, GUEST_RESTART_NEVER);
}

// The rest of force_signal, with the signal to deliver (0: none, the tracer suppressed it) and its
// siginfo: then the other deliverable signals.
static void force_after(KernelTask *task, GuestContext *regs, int signal, const LinuxSignalfdSiginfo *taken) {
    KernelProcess *process = task->process;
    if (task->exiting) return;
    if (signal && (task->signal_mask & signal_bit(signal))) {
        kernel_signal_queue_post(&task->pending, taken);
        signal = 0;
    }
    // No signal (the tracer suppressed it), or one the thread ignores (it replaced it): nothing.
    const LinuxSigAction *action = signal ? kernel_signal_action(process, signal) : NULL;
    if (action && action->handler == KERNEL_SIG_DFL) {
        default_action(process, signal);
    } else if (action && action->handler != KERNEL_SIG_IGN && enter_handler(task, regs, signal, taken)) {
        set_action(process, SIGSEGV_, (LinuxSigAction){0});
        default_action(process, SIGSEGV_);
    }
    kernel_process_end_apply(process); // when the host ends this guest process alone
    deliver(task, regs, (uint64_t)NO_SYSCALL, 0, GUEST_RESTART_NEVER);
}

static void force_signal(KernelTask *task, const LinuxSignalfdSiginfo *info) {
    int signal = (int)info->ssi_signo;
    KernelProcess *process = task->process;
    GuestContext *regs = task->regs;
    if (!regs || !delivers(process) || signal < 1 || signal > 64 || task->exiting) return;
    task->regs = NULL;
    int blocked = (task->signal_mask & signal_bit(signal)) != 0;
    // As strace's "--- SIGSEGV {...} ---": what the thread did that it is sent, and whether it may
    // take it (a blocked or ignored one ends the process). Whichever calls are traced, as strace's.
    if (linux_trace_mask())
        fprintf(stderr, "[trace:sig %d] fault: signal %d code %d address %#llx at %#llx, sp %#llx%s\n", task->tid, signal,
                info->ssi_code, (unsigned long long)info->ssi_addr, (unsigned long long)process->abi->program_counter(regs),
                (unsigned long long)process->abi->stack_pointer(regs), blocked ? ", blocked" : "");
    if (blocked || kernel_signal_action(process, signal)->handler == KERNEL_SIG_IGN) {
        set_action(process, signal, (LinuxSigAction){0});
        if (blocked) kernel_signal_swap_mask(task, task->signal_mask & ~signal_bit(signal));
    }
    // As any other, the signal stops a traced thread first (a debugger's breakpoint is this
    // SIGTRAP), and goes on as its tracer says (force_after): suppressed, replaced, or passed on.
    if (kernel_ptrace_traced(task) && kernel_ptrace_stop_signal(task, -1, info)) {
        task->trace_stop.forced = 1;
        return;
    }
    force_after(task, regs, signal, info);
}

// The stop the thread is in is over (kernel_ptrace_hold returned 0). After a signal-delivery-stop
// delivery goes on from where it stopped, with the signal the tracer passed on. After a system
// call stop the signal is sent (Linux's ptrace_report_syscall), and what follows is ptrace's to say
// (kernel_ptrace_go_on): another stop, the call run again, or delivery as after the call.
static void resume_delivery(KernelTask *task, GuestContext *regs) {
    LinuxSignalfdSiginfo info = {0};
    KernelTraceStop *stop = &task->trace_stop;
    int point = stop->point;
    int signal = kernel_ptrace_resume(task, &info);
    if (point == KERNEL_TRACE_SIGNAL && stop->forced) {
        force_after(task, regs, signal, &info);
        return;
    }
    if (point == KERNEL_TRACE_SIGNAL) {
        deliver_after(task, regs, stop->number, stop->interrupted, (GuestRestart)stop->restart, signal, &info);
        return;
    }
    if (signal) {
        kernel_signal_queue_post(&task->pending, &info);
        kernel_observe_exit(task, KERNEL_EXIT_SIGNAL);
    }
    if (kernel_ptrace_go_on(task, regs) != KERNEL_TRACE_DELIVER) return;
    // The tracer may have changed the result: an EINTR it made something else is no interruption.
    int interrupted = stop->interrupted && task->process->abi->syscall_value(regs) == -LINUX_EINTR;
    deliver(task, regs, stop->number, interrupted, (GuestRestart)stop->restart);
}

void kernel_signal_fault(KernelTask *task, int signal, int32_t code, uint64_t address) {
    LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signal, .ssi_code = code, .ssi_addr = address};
    // A page fault, to perf.
    if (signal == SIGSEGV_ || signal == SIGBUS_) kernel_perf_fault(kernel_process_perf(task->process), task);
    force_signal(task, &info);
}

// ---- Stopping the other threads -----------------------------------------------------------------

// Whether `other` is out of guest code as `how` wants it: for KERNEL_STOP_END only once it left the
// thread list, so one still in it is not; for KERNEL_STOP_PARK once it parked, or is ending anyway.
static int stopped(const KernelTask *other, KernelStopHow how) {
    return how == KERNEL_STOP_PARK && (other->parked || other->exiting);
}

// Whether every thread of `process` but `task` (NULL: every thread) is stopped. A thread that runs a
// vfork child is back first: the child runs in the process's memory (core/task/vfork.h).
static int others_stopped(const KernelProcess *process, const KernelTask *task, KernelStopHow how) {
    if (process->vfork_children) return 0;
    for (const KernelTask *other = process->tasks; other; other = other->next_task)
        if (other != task && !stopped(other, how)) return 0;
    return 1;
}

static int all_stopped(const KernelTask *task, KernelStopHow how) { return others_stopped(task->process, task, how); }

// Marks the threads of `process` but `task` (NULL: every thread) as `how` says, the first time,
// and interrupts each one not stopped.
static void stop_threads(KernelProcess *process, KernelTask *task, KernelStopHow how) {
    const LinuxSignalfdSiginfo kill = {.ssi_signo = KERNEL_SIGKILL};
    if (how == KERNEL_STOP_PARK) atomic_store_explicit(&process->freezing, 1u, memory_order_release);
    for (KernelTask *other = process->tasks; other; other = other->next_task) {
        if (other == task || stopped(other, how)) continue;
        if (how == KERNEL_STOP_END && !other->exiting) {
            other->exiting = 1;
            kernel_signal_queue_post(&other->pending, &kill);
        }
        interrupt(process, other);
    }
    signals_changed(process);
}

static void stop_others(KernelTask *task, KernelStopHow how) { stop_threads(task->process, task, how); }

// A wait of kernel_signal_stop_others, within the one that was going on when it began, if any:
// an execve during a freeze.
typedef struct KernelStopWait {
    KernelThreadBlocker changed;
    struct KernelStopWait *outer;
} KernelStopWait;

// KERNEL_STOP_END where the call parks (execve's B, refactor/35-exec-phases.md). Each run marks and
// interrupts the threads still in the list, which also wakes those parked as this one is; the run
// that finds them gone goes on. With the list's locks held, a thread that leaves after the look
// changes signal_events after `seen` is read.
static int park_until_ended(KernelTask *task) {
    KernelProcess *process = task->process;
    stop_others(task, KERNEL_STOP_END);
    uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
    if (all_stopped(task, KERNEL_STOP_END)) return 0;
    return (int)kernel_park_hold_word_killable(task, kernel_signal_word_wait, process, &process->signal_events, seen,
                                               kernel_clock_monotonic_ns() + KICK_AGAIN_NS);
}

int kernel_signal_stop_others(KernelTask *task, KernelStopHow how) {
    KernelProcess *process = task->process;
    if (task->exiting) return -LINUX_EINTR;
    if (how == KERNEL_STOP_END && kernel_park_may(task)) return park_until_ended(task);
    KernelStopWait wait = {.outer = process->stop_waiter};
    kernel_blocker_init(&wait.changed);
    process->stop_waiter = &wait;
    stop_others(task, how);
    while (!task->exiting && !all_stopped(task, how)) {
        // Reset under the list's locks: a thread that leaves or parks after this wakes the wait.
        kernel_blocker_reset(&wait.changed);
        kernel_block_begin(task);
        int woken = kernel_blocker_wait_until(&wait.changed, kernel_clock_monotonic_ns() + KICK_AGAIN_NS);
        kernel_block_end(task);
        if (woken == -LINUX_ETIMEDOUT && !task->exiting) stop_others(task, how);
    }
    // Either may end first (an execve's, while the freeze it began within waits for its thread to
    // park): this one leaves the chain wherever it is in it, under the list's locks.
    KernelStopWait **link = &process->stop_waiter;
    while (*link != &wait) link = &(*link)->outer;
    *link = wait.outer;
    kernel_blocker_destroy(&wait.changed);
    return task->exiting ? -LINUX_EINTR : 0;
}

// The waits of kernel_signal_stop_others that sleep where they are look again.
static void stop_waiters_woken(KernelProcess *process) {
    for (KernelStopWait *wait = process->stop_waiter; wait; wait = wait->outer) kernel_blocker_signal(&wait->changed, 0);
}

void kernel_signal_events_changed(KernelProcess *process) { signals_changed(process); }

void kernel_signal_stop_woken(KernelProcess *process) {
    stop_waiters_woken(process);
    signals_changed(process); // a parked execve's (park_until_ended)
}

void kernel_signal_freeze(KernelTask *freezer) { kernel_signal_stop_others(freezer, KERNEL_STOP_PARK); }

void kernel_signal_freeze_begin(KernelProcess *process) { stop_threads(process, NULL, KERNEL_STOP_PARK); }

int kernel_signal_frozen(const KernelProcess *process) { return others_stopped(process, NULL, KERNEL_STOP_PARK); }

void kernel_signal_thaw(KernelProcess *process) {
    atomic_store_explicit(&process->freezing, 0u, memory_order_release);
    signals_changed(process); // the parked threads look again
}

// ---- A debugger's all-stop ----------------------------------------------------------------------

// The locks a freezer holds, in the order of the hierarchy, as kernel_snapshot_freeze takes them.
static void freezer_locks(KernelTask *task) {
    kernel_lock_acquire(task, KSYS_LOCK_FD);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
}

int kernel_debug_stop_others(KernelTask *task, GuestContext *regs) {
    if (task->locks_held) return -LINUX_EDEADLK;
    KernelProcess *process = task->process;
    KernelTask *current = kernel_current;
    kernel_current = task;
    int error;
    for (;;) {
        // Another freeze first: parked here, the thread is one of its threads, its registers in
        // its task->regs (for another thread's debugger stop, or a snapshot).
        kernel_signal_park(task, regs);
        kernel_lock_release(task);
        if (task->exiting) {
            error = -LINUX_EINTR;
            break;
        }
        freezer_locks(task);
        // Under the thread list's locks: no other freeze began since the park.
        if (!held(process)) {
            error = kernel_signal_stop_others(task, KERNEL_STOP_PARK);
            if (error) kernel_signal_thaw(process);
            break;
        }
        kernel_lock_release(task);
    }
    kernel_lock_release(task);
    kernel_current = current;
    return error;
}

void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context) {
    KernelTask *current = kernel_current;
    kernel_current = task;
    freezer_locks(task);
    each(context, task, NULL);
    for (KernelTask *other = task->process->tasks; other; other = other->next_task)
        if (other != task && other->parked && other->regs) each(context, other, other->regs);
    kernel_lock_release(task);
    kernel_current = current;
}

void kernel_debug_resume_others(KernelTask *task) {
    KernelTask *current = kernel_current;
    kernel_current = task;
    freezer_locks(task);
    kernel_signal_thaw(task->process);
    kernel_lock_release(task);
    kernel_current = current;
}

// Whether a traced thread runs through its process's job-control stop: its tracer restarted it from
// its group-stop (core/task/ptrace.h). A freeze holds it all the same.
static int runs_through(const KernelTask *task) {
    return task->trace_stop.group_left && !atomic_load_explicit(&task->process->freezing, memory_order_acquire);
}

int kernel_signal_hold(KernelTask *task, GuestContext *regs, KernelHoldWait *wait) {
    KernelProcess *process = task->process;
again:
    // A stop for its tracer first: what follows goes on once it is over, and may stop again.
    while (task->trace_stop.stopped) {
        if (kernel_ptrace_hold(task, regs, wait)) return 1;
        resume_delivery(task, regs);
    }
    // A vfork child that delivery ended does not stop: the host ends it.
    if (kernel_vfork_killed(process)) return 0;
    int traced = kernel_ptrace_traced(task);
    // A job-control stop it ran through, or was reported to its tracer in, is over.
    if (!task->parked && !atomic_load_explicit(&process->job_stop, memory_order_acquire))
        task->trace_stop.group_left = task->trace_stop.group_reported = 0;
    if (!task->parked) {
        if (!delivers(process)) return 0;
        if (parks_stops(process)) report_continued(process);
        if (!held(process) || task->exiting || (traced && runs_through(task))) {
            kernel_ptrace_apply_step(task, regs);
            return 0;
        }
        // The freezer reads the thread under the process's locks; the wait lets them go.
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        task->regs = regs;
        task->parked = 1;
        stop_waiters_woken(process); // the freezer looks again
    } else if (wait->deadline_ns >= 0 && kernel_clock_monotonic_ns() >= wait->deadline_ns) {
        // Threads that have not parked yet are interrupted again after a while ("Stops").
        interrupt_running(process, task);
    }
    // A traced thread stops for its tracer where it parks: its group-stop, a trap, the end of the
    // stop while it listens. Restarted, it parks on, or runs through the stop.
    if (traced && kernel_ptrace_group_stop(task, regs, (int)atomic_load_explicit(&process->job_stop, memory_order_acquire)))
        goto again;
    uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
    if (!held(process) || task->exiting || (traced && runs_through(task))) {
        task->parked = 0;
        task->regs = NULL;
        if (parks_stops(process)) report_continued(process);
        kernel_ptrace_apply_step(task, regs);
        return 0;
    }
    *wait = (KernelHoldWait){
        .wait = kernel_signal_word_wait,
        .context = process,
        .word = &process->signal_events,
        .seen = seen,
        .deadline_ns = !parks_stops(process) || report_stopped(process) ? -1
                                                                        : kernel_clock_monotonic_ns() + KICK_AGAIN_NS,
    };
    return 1;
}

void kernel_signal_park(KernelTask *task, GuestContext *regs) {
    // The host's wait (HostThread.wait_signal) lets go of the locks kernel_current holds.
    KernelTask *current = kernel_current;
    kernel_current = task;
    KernelHoldWait wait = {.deadline_ns = -1}; // no deadline until a hold sets one
    while (kernel_signal_hold(task, regs, &wait)) kernel_hold_wait(task, &wait);
    kernel_current = current;
}

// ---- System calls -------------------------------------------------------------------------------

// Sets the alternate stack from `stack` as sigaltstack and sigreturn do, with the thread at `sp`.
static int64_t set_altstack(KernelTask *task, const LinuxStackT *stack, uint64_t sp) {
    if (on_altstack(task, sp)) return -LINUX_EPERM;
    int32_t mode = stack->ss_flags & ~SS_AUTODISARM_;
    if (mode != 0 && mode != LINUX_SS_ONSTACK && mode != LINUX_SS_DISABLE) return -LINUX_EINVAL;
    if (mode == LINUX_SS_DISABLE) {
        task->altstack = (LinuxStackT){0};
        return 0;
    }
    if (stack->ss_size < task->process->abi->min_signal_stack) return -LINUX_ENOMEM;
    task->altstack = (LinuxStackT){.ss_sp = stack->ss_sp, .ss_size = stack->ss_size,
                                   .ss_flags = stack->ss_flags & SS_AUTODISARM_};
    return 0;
}

int64_t kernel_sigaltstack(KernelTask *task, uint64_t ss, uint64_t old_ss) {
    const GuestMemory *memory = task->process->memory;
    if (!delivers(task->process) || !task->regs) return -LINUX_ENOSYS;
    uint64_t sp = task->process->abi->stack_pointer(task->regs);
    LinuxStackT update, old = task->altstack;
    old.ss_flags = !old.ss_size ? LINUX_SS_DISABLE : old.ss_flags | (on_altstack(task, sp) ? LINUX_SS_ONSTACK : 0);
    if (ss && guest_copy_in(memory, ss, &update, sizeof(update))) return -LINUX_EFAULT;
    if (ss) {
        int64_t error = set_altstack(task, &update, sp);
        if (error) return error;
    }
    if (old_ss && guest_copy_out(memory, old_ss, &old, sizeof(old))) return -LINUX_EFAULT;
    return 0;
}

static int64_t sigreturn(KernelTask *task, int legacy) {
    KernelProcess *process = task->process;
    GuestContext *regs = task->regs;
    if (!delivers(process) || !regs) return -LINUX_ENOSYS;
    if (legacy && !process->abi->signal_frame_pop_legacy) return -LINUX_ENOSYS;
    uint64_t mask;
    LinuxStackT altstack = {0};
    int failed = legacy ? process->abi->signal_frame_pop_legacy(process->memory, signal_layout(process), regs, &mask, &altstack)
                        : process->abi->signal_frame_pop(process->memory, signal_layout(process), regs, &mask, &altstack);
    if (failed) {
        // A frame that cannot be read back (or holds state the CPU would refuse) ends the thread;
        // what it says of the mask and the alternate stack is not to be trusted either.
        if (linux_trace_mask())
            fprintf(stderr, "[trace:sig %d] no frame to return from at sp %#llx (error %d): SIGSEGV\n", task->tid,
                    (unsigned long long)process->abi->stack_pointer(regs), failed);
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        set_action(process, SIGSEGV_, (LinuxSigAction){0});
        default_action(process, SIGSEGV_);
        return process->abi->syscall_value(regs);
    }
    kernel_signal_swap_mask(task, mask);
    if (!legacy) set_altstack(task, &altstack, process->abi->stack_pointer(regs)); // as Linux: errors are ignored
    return process->abi->syscall_value(regs);
}

int64_t kernel_sigreturn(KernelTask *task) { return sigreturn(task, 0); }
int64_t kernel_sigreturn_legacy(KernelTask *task) { return sigreturn(task, 1); }

// The parked wait's sleep on the process's signal_events (KernelParkWordWait): the host's
// (HostThread.wait_signal), until `deadline_ns`.
int kernel_signal_word_wait(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen,
                            int64_t deadline_ns) {
    (void)task, (void)events;
    KernelProcess *process = context;
    if (deadline_ns < 0) return process->host->thread->wait_signal(process, seen, NULL);
    int64_t left = deadline_ns - kernel_clock_monotonic_ns();
    return left <= 0 ? -LINUX_ETIMEDOUT : process->host->thread->wait_signal(process, seen, &left);
}

// Waits until a signal is deliverable; then the call is interrupted (kernel_syscall_exit). Where
// the call may, it parks on the process's signal_events (core/event/park.h).
static int64_t wait_deliverable(KernelTask *task) {
    KernelProcess *process = task->process;
    for (;;) {
        uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
        if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
        if (kernel_park_may(task))
            return kernel_park_hold_word(task, kernel_signal_word_wait, process, &process->signal_events, seen, -1);
        process->host->thread->wait_signal(process, seen, NULL);
    }
}

int64_t kernel_sigsuspend(KernelTask *task, uint64_t mask, uint64_t sigsetsize) {
    KernelProcess *process = task->process;
    if (!delivers(process)) return -LINUX_ENOSYS;
    uint64_t wait_mask;
    if (sigsetsize != sizeof(uint64_t)) return -LINUX_EINVAL;
    if (guest_copy_in(process->memory, mask, &wait_mask, sizeof(wait_mask))) return -LINUX_EFAULT;
    return kernel_sigsuspend_mask(task, wait_mask);
}

int64_t kernel_sigsuspend_mask(KernelTask *task, uint64_t mask) {
    if (!delivers(task->process)) return -LINUX_ENOSYS;
    // In force until the call returns, and after, until the signals it let in are delivered; once
    // only, however often a parked call runs again.
    kernel_signal_wait_mask_begin(task, mask);
    return wait_deliverable(task);
}

int64_t kernel_pause(KernelTask *task) {
    return delivers(task->process) ? wait_deliverable(task) : -LINUX_ENOSYS;
}

int64_t kernel_sigpending(KernelTask *task, uint64_t set, uint64_t sigsetsize) {
    if (!delivers(task->process)) return -LINUX_ENOSYS;
    if (sigsetsize > sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t pending = (kernel_signal_queue_pending(&task->pending) |
                        kernel_signal_queue_pending(&task->process->shared_pending)) & task->signal_mask;
    return guest_copy_out(task->process->memory, set, &pending, sigsetsize) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sigtimedwait(KernelTask *task, uint64_t set, uint64_t info, uint64_t timeout, uint64_t sigsetsize) {
    enum { NANOSECONDS = 1000000000 };
    KernelProcess *process = task->process;
    if (!delivers(process)) return -LINUX_ENOSYS;
    if (sigsetsize != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t wanted;
    if (guest_copy_in(process->memory, set, &wanted, sizeof(wanted))) return -LINUX_EFAULT;
    wanted &= ~KERNEL_SIGNAL_UNBLOCKABLE;
    int64_t remaining = 0, limit[2];
    if (timeout) {
        if (guest_copy_in(process->memory, timeout, limit, sizeof(limit))) return -LINUX_EFAULT;
        if (limit[0] < 0 || limit[1] < 0 || limit[1] >= NANOSECONDS) return -LINUX_EINVAL;
        remaining = limit[0] > INT64_MAX / NANOSECONDS - 1 ? INT64_MAX : limit[0] * NANOSECONDS + limit[1];
    }
    // Where the call may, it parks on the process's signal_events (core/event/park.h), its timeout
    // fixed when it first ran.
    int parking = kernel_park_may(task);
    int64_t deadline = parking && timeout ? kernel_park_timeout(task, remaining) : -1;
    for (;;) {
        uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
        LinuxSignalfdSiginfo taken;
        int signal = take_signal(task, wanted, &taken);
        if (signal) {
            LinuxSigInfo out;
            kernel_siginfo_encode(&taken, &out);
            return info && guest_copy_out(process->memory, info, &out, sizeof(out)) ? -LINUX_EFAULT : signal;
        }
        // Another signal is deliverable: it interrupts the wait (kernel_syscall_exit).
        if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
        if (parking) {
            if (timeout && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
            return kernel_park_hold_word(task, kernel_signal_word_wait, process, &process->signal_events, seen, deadline);
        }
        if (timeout && remaining <= 0) return -LINUX_EAGAIN;
        process->host->thread->wait_signal(process, seen, timeout ? &remaining : NULL);
    }
}

// Sends signal `signal` with `info` to the guest's ids (kernel_process_signal).
static int64_t send_from(KernelTask *task, HostSignalTarget kind, int64_t target, int64_t group, uint64_t signal,
                         LinuxSignalfdSiginfo *info) {
    if (signal > 64) return -LINUX_EINVAL;
    if (kind == HOST_SIGNAL_PROCESS && target == INT32_MIN) return -LINUX_ESRCH; // no process group
    info->ssi_signo = (uint32_t)signal;
    return kernel_process_signal(task, kind, (int32_t)target, (int32_t)group, info);
}

// What kill and tkill send: who sent it.
static LinuxSignalfdSiginfo sent_by(const KernelTask *task, int32_t code) {
    return (LinuxSignalfdSiginfo){.ssi_code = code, .ssi_pid = (uint32_t)task->process->pid,
                                  .ssi_uid = kernel_task_cred(task)->uid};
}

int64_t kernel_kill(KernelTask *task, int64_t pid, uint64_t signal) {
    LinuxSignalfdSiginfo info = sent_by(task, LINUX_SI_USER);
    return send_from(task, HOST_SIGNAL_PROCESS, (int32_t)pid, 0, signal, &info);
}

int64_t kernel_tkill(KernelTask *task, int64_t tid, uint64_t signal) {
    if ((int32_t)tid <= 0) return -LINUX_EINVAL;
    LinuxSignalfdSiginfo info = sent_by(task, LINUX_SI_TKILL);
    return send_from(task, HOST_SIGNAL_THREAD, (int32_t)tid, 0, signal, &info);
}

int64_t kernel_tgkill(KernelTask *task, int64_t tgid, int64_t tid, uint64_t signal) {
    if ((int32_t)tid <= 0 || (int32_t)tgid <= 0) return -LINUX_EINVAL;
    LinuxSignalfdSiginfo info = sent_by(task, LINUX_SI_TKILL);
    return send_from(task, HOST_SIGNAL_THREAD, (int32_t)tid, (int32_t)tgid, signal, &info);
}

// rt_sigqueueinfo and rt_tgsigqueueinfo: the siginfo at `info`, to process `tgid` or its thread `tid`.
static int64_t queue_info(KernelTask *task, HostSignalTarget kind, int64_t tgid, int64_t tid, uint64_t signal,
                          uint64_t info) {
    LinuxSigInfo in;
    if (guest_copy_in(task->process->memory, info, &in, sizeof(in))) return -LINUX_EFAULT;
    // Only the kernel sends the codes from 0 up, and tkill's, to another process
    // (check_permission's rule for rt_sigqueueinfo).
    if ((in.code >= 0 || in.code == LINUX_SI_TKILL) && (int32_t)tgid != task->process->pid) return -LINUX_EPERM;
    LinuxSignalfdSiginfo queued;
    kernel_siginfo_decode(&in, &queued, 0);
    return send_from(task, kind, kind == HOST_SIGNAL_THREAD ? (int32_t)tid : (int32_t)tgid,
                kind == HOST_SIGNAL_THREAD ? (int32_t)tgid : 0, signal, &queued);
}

int64_t kernel_rt_sigqueueinfo(KernelTask *task, int64_t tgid, uint64_t signal, uint64_t info) {
    return queue_info(task, HOST_SIGNAL_PROCESS, tgid, 0, signal, info);
}

int64_t kernel_rt_tgsigqueueinfo(KernelTask *task, int64_t tgid, int64_t tid, uint64_t signal, uint64_t info) {
    if ((int32_t)tid <= 0 || (int32_t)tgid <= 0) return -LINUX_EINVAL;
    return queue_info(task, HOST_SIGNAL_THREAD, tgid, tid, signal, info);
}

int64_t kernel_signal_pid(KernelTask *task, int32_t pid, KernelSignalScope scope, uint64_t signal, uint64_t info) {
    KernelProcess *process = task->process;
    int32_t visible = kernel_ptable_pid_visible(kernel_process_table(process), process->pid, pid);
    if (!visible) return -LINUX_ESRCH;
    LinuxSignalfdSiginfo queued;
    if (info) {
        LinuxSigInfo in;
        if (guest_copy_in(process->memory, info, &in, sizeof(in))) return -LINUX_EFAULT;
        if (in.signo != (int32_t)signal) return -LINUX_EINVAL;
        // Only the kernel sends the codes from 0 up, and tkill's, to another thread or to a group.
        if ((pid != task->tid || scope == KERNEL_SIGNAL_TO_GROUP) && (in.code >= 0 || in.code == LINUX_SI_TKILL))
            return -LINUX_EPERM;
        kernel_siginfo_decode(&in, &queued, 0);
    } else {
        queued = sent_by(task, scope == KERNEL_SIGNAL_TO_THREAD ? LINUX_SI_TKILL : LINUX_SI_USER);
    }
    if (scope == KERNEL_SIGNAL_TO_THREAD) return send_from(task, HOST_SIGNAL_THREAD, visible, 0, signal, &queued);
    // To the process of `pid`, which may be one of its threads (a /proc/TID directory, a pidfd of
    // PIDFD_THREAD), or to that process's group.
    KernelPidRecord record;
    int32_t process_id = kernel_ptable_get(kernel_process_table(process), pid, &record)
                             ? 0 : kernel_ptable_pid_visible(kernel_process_table(process), process->pid, record.tgid);
    if (!process_id) return -LINUX_ESRCH;
    if (scope == KERNEL_SIGNAL_TO_GROUP) {
        int64_t group = kernel_job_control(task, JOB_GET_GROUP, process_id, 0);
        if (group <= 0) return group < 0 ? group : -LINUX_ESRCH;
        return send_from(task, HOST_SIGNAL_PROCESS, -group, 0, signal, &queued);
    }
    return send_from(task, HOST_SIGNAL_PROCESS, process_id, 0, signal, &queued);
}
