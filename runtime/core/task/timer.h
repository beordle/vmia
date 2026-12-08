#ifndef ELF_RUNTIME_CORE_TIMER_H
#define ELF_RUNTIME_CORE_TIMER_H

// A process's timers (refactor/31-timers.md): ITIMER_REAL (setitimer, getitimer, alarm) and the
// POSIX timers (timer_create and the rest), as Linux's kernel/time/itimer.c and posix-timers.c
// keep them. They are the process's own (KernelProcess.timers), made at the first use. What drives
// them posts each timer's signal at its expiry, as the kernel would: core picks the receiving
// thread and interrupts it (kernel_signal_post), as it does for SIGCHLD. Under 1:1 that is a timer
// thread of the process (HostThread.start), which sleeps until the earliest expiry; under M:1
// (KernelProcess.sched, core/sched/sched.h) an entry of the scheduler's time queue at the earliest
// expiry, which posts between two slices and needs no thread. The two differ only in how they wait
// (refactor/36-scheduler.md, section 3).
//
// A vfork child is a process of its own, as on Linux (CLONE_VM without CLONE_THREAD): it starts
// with no timers, may set its own while it runs in its parent's memory, and keeps ITIMER_REAL across
// its execve. Its timer thread runs in the host process it borrows; the parent takes the thread back
// only once that thread has ended (kernel_timers_end, from kernel_vfork_join), so nothing it posts
// outlives the child's process.

#include "core/abi_wire.h"

#include <stdint.h>

struct KernelProcess;
struct KernelTask;
typedef struct KernelTimers KernelTimers;

enum {
    KERNEL_TIMERS_MAX = 512, // POSIX timers a process may have at once (Linux bounds them by memory)
};

// The system calls. `which`, `value` and the rest as the guest passed them; 0 or a negative Linux
// errno, or what the call returns.
int64_t kernel_sys_getitimer(struct KernelTask *task, uint64_t which, uint64_t value);
int64_t kernel_sys_setitimer(struct KernelTask *task, uint64_t which, uint64_t value, uint64_t old);
int64_t kernel_sys_alarm(struct KernelTask *task, uint64_t seconds);
int64_t kernel_sys_timer_create(struct KernelTask *task, uint64_t clock, uint64_t event, uint64_t created);
int64_t kernel_sys_timer_settime(struct KernelTask *task, uint64_t id, uint64_t flags, uint64_t value, uint64_t old);
int64_t kernel_sys_timer_gettime(struct KernelTask *task, uint64_t id, uint64_t value);
int64_t kernel_sys_timer_getoverrun(struct KernelTask *task, uint64_t id);
int64_t kernel_sys_timer_delete(struct KernelTask *task, uint64_t id);

// A signal of one of the process's POSIX timers (SI_TIMER) leaves its queue for the guest (signal
// delivery, sigtimedwait, a signalfd read): its si_overrun is the expiries it missed since it was
// posted, which timer_getoverrun reports from now on, and the timer may post again. 0: the signal
// is of a setting the timer no longer has (set again, deleted, an exec since), and is dropped, as
// Linux drops it (its si_sys_private sequence): sigpending saw it, no one takes it.
int kernel_timer_taken(struct KernelProcess *process, LinuxSignalfdSiginfo *info);

// The process in a fork child that the host's fork copied: it has no timers, and no timer thread.
void kernel_timers_forked(struct KernelProcess *process);
// execve: the POSIX timers go; ITIMER_REAL stays, as Linux keeps it.
void kernel_timers_on_exec(struct KernelProcess *process);
// The process ends: its timers stop, and its timer thread ends.
void kernel_timers_release(struct KernelProcess *process);
// The process's memory is about to go while its host process goes on (a vfork child the parent's
// thread leaves, an in-process child that ended, core/task/inprocess.h): its timers stop, and once
// the timer thread has ended (at once under M:1) they are freed. `waiter`, the thread that waits,
// lets go of its locks meanwhile (kernel_block_begin): the timer thread may be waiting for them to
// post. NULL for a caller that holds none.
void kernel_timers_end(struct KernelProcess *process, struct KernelTask *waiter);
// In a host process the host's fork made, which has no timer thread: process `from`'s timers
// become `to`'s, whose own copy goes (kernel_vfork_become: a vfork child becomes the new host
// process's own). `from` has none after.
void kernel_timers_move(struct KernelProcess *to, struct KernelProcess *from);
// In a host process the host's fork made: the copy of a process's timers that no thread here runs
// goes (a vfork child of another thread, the outer ones of a vfork chain).
void kernel_timers_forget(struct KernelProcess *process);

// ITIMER_REAL as an execve that starts another worker hands it over (core/task/exec_record.c):
// what is left of it and its interval, in nanoseconds (both 0: not running).
typedef struct {
    int64_t value, interval;
} KernelItimerState;
void kernel_timers_export_real(struct KernelProcess *process, KernelItimerState *out);
void kernel_timers_import_real(struct KernelProcess *process, const KernelItimerState *state);

#endif
