#ifndef ELF_RUNTIME_CORE_TIMER_H
#define ELF_RUNTIME_CORE_TIMER_H

// A process's timers (refactor/31-timers.md): ITIMER_REAL (setitimer, getitimer, alarm) and the
// POSIX timers (timer_create and the rest), as Linux's kernel/time/itimer.c and posix-timers.c
// keep them. They are the process's own (KernelProcess.timers), made at the first use. A timer
// thread of the process (HostThread.start) sleeps until the earliest expiry and posts each
// timer's signal there, as the kernel would: core picks the receiving thread and interrupts it
// (kernel_signal_post), as it does for SIGCHLD.
//
// A vfork child has none of its own while it runs in its parent's memory (POSIX lets it call only
// _exit and execve): its calls are ENOSYS there, as they were before core had timers.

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
// posted, which timer_getoverrun reports from now on, and the timer may post again.
void kernel_timer_taken(struct KernelProcess *process, LinuxSignalfdSiginfo *info);

// The process in a fork child that the host's fork copied: it has no timers, and no timer thread.
void kernel_timers_forked(struct KernelProcess *process);
// execve: the POSIX timers go; ITIMER_REAL stays, as Linux keeps it.
void kernel_timers_on_exec(struct KernelProcess *process);
// The process ends: its timers stop, and its timer thread ends.
void kernel_timers_release(struct KernelProcess *process);

// ITIMER_REAL as an execve that starts another worker hands it over (core/task/exec_record.c):
// what is left of it and its interval, in nanoseconds (both 0: not running).
typedef struct {
    int64_t value, interval;
} KernelItimerState;
void kernel_timers_export_real(struct KernelProcess *process, KernelItimerState *out);
void kernel_timers_import_real(struct KernelProcess *process, const KernelItimerState *state);

#endif
