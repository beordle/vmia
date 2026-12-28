// The guest's clocks (core/task/clock.h).

#include "core/task/clock.h"
#include "core/linux_errno.h"
#include "core/event/epoll.h"
#include "core/instance/instance.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/task/vdso.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "core/sched/sched.h"
#include "core/task/task.h"

#include <stdatomic.h>

static _Atomic int64_t offset;
static _Atomic int64_t cntvct_offset;
static _Atomic int64_t prior_suspend;

void kernel_clock_start(int64_t monotonic, int64_t boottime) {
    kernel_clock_set_offset_ns(-monotonic);
    atomic_store(&prior_suspend, boottime - monotonic);
}

static int64_t clock_offset(uint32_t clock) {
    int64_t result = kernel_clock_offset_ns();
    if (clock == KERNEL_CLOCK_BOOTTIME) result -= atomic_load(&prior_suspend);
    return result;
}

int64_t kernel_clock_boottime_ns(void) {
    int64_t time[2];
    if (host_clock_sample(KERNEL_CLOCK_BOOTTIME, 0, time)) return kernel_clock_monotonic_ns();
    return time[0] * INT64_C(1000000000) + time[1] + clock_offset(KERNEL_CLOCK_BOOTTIME);
}

int64_t kernel_clock_monotonic_ns(void) {
    return host_clock_monotonic_ns() + atomic_load_explicit(&offset, memory_order_relaxed);
}

// ---- The instance's wall clock (clock.h) ---------------------------------------------------------

static KernelClockWall own_wall;
static KernelClockWall *wall = &own_wall;

void kernel_clock_attach(KernelClockWall *instance_wall) { wall = instance_wall ? instance_wall : &own_wall; }

KernelClockWall *kernel_clock_wall(void) { return wall; }

static int64_t realtime_offset(void) { return atomic_load_explicit(&wall->realtime_offset, memory_order_relaxed); }

int64_t kernel_clock_realtime_ns(void) { return host_clock_realtime_ns() + realtime_offset(); }

int64_t kernel_clock_rtc_ns(void) { return host_clock_realtime_ns() + atomic_load(&wall->rtc_offset); }

void kernel_clock_set_rtc_ns(int64_t ns) { atomic_store(&wall->rtc_offset, ns - host_clock_realtime_ns()); }

// Whether `clock` reads the wall clock, and so carries the instance's offset from the host's.
static int is_wall_clock(uint32_t clock) {
    return clock == KERNEL_CLOCK_REALTIME || clock == KERNEL_CLOCK_REALTIME_COARSE || clock == KERNEL_CLOCK_TAI;
}

// The clock an alarm clock reads and sleeps on (the instance has an RTC, /dev/rtc0, which Linux's
// alarm clocks need); `clock` itself for any other.
static uint32_t alarm_base(uint32_t clock) {
    return clock == KERNEL_CLOCK_REALTIME_ALARM ? KERNEL_CLOCK_REALTIME
           : clock == KERNEL_CLOCK_BOOTTIME_ALARM ? KERNEL_CLOCK_BOOTTIME
                                                  : clock;
}

static int64_t moved_wall(KernelTask *task, int64_t offset) {
    atomic_store(&wall->realtime_offset, offset);
    atomic_fetch_add(&wall->generation, 1);
    guest_vdso_clock_changed(); // this process's page now, the others' at their next system call
    Instance *instance = task->process ? task->process->instance : NULL;
    if (instance && instance->events) kernel_timerfd_realtime_changed(instance);
    return 0;
}

enum { NS_PER_SECOND_ = 1000000000, NS_PER_MICROSECOND = 1000 };
// Linux's TIME_SETTOD_SEC_MAX: KTIME_SEC_MAX less 30 years of uptime.
static const int64_t SETTOD_SECONDS_MAX = INT64_C(9223372036) - INT64_C(30) * 365 * 86400;

// Linux's do_sys_settimeofday64: `time` (seconds and nanoseconds, NULL: none) and `zone` (minutes
// west and DST, NULL: none), each copied in and checked as its caller checks it.
static int64_t set_time_of_day(KernelTask *task, const int64_t *time, const int32_t *zone) {
    if (time && (time[0] < 0 || time[1] < 0 || time[1] >= NS_PER_SECOND_ || time[0] >= SETTOD_SECONDS_MAX))
        return -LINUX_EINVAL;
    if (!kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_TIME)) return -LINUX_EPERM;
    if (zone) {
        if (zone[0] > 15 * 60 || zone[0] < -15 * 60) return -LINUX_EINVAL;
        atomic_store(&wall->tz_minuteswest, zone[0]);
        atomic_store(&wall->tz_dsttime, zone[1]);
        // The first time the zone is set without a time, the clock was kept in local time (an RTC
        // that keeps it): it goes to UTC (timekeeping_warp_clock).
        if (!atomic_exchange(&wall->tz_set, 1) && !time && zone[0])
            moved_wall(task, realtime_offset() + (int64_t)zone[0] * 60 * NS_PER_SECOND_);
    }
    if (time) moved_wall(task, time[0] * NS_PER_SECOND_ + time[1] - host_clock_realtime_ns());
    return 0;
}

int64_t kernel_clock_settime_guest(KernelTask *task, const uint64_t args[6]) {
    uint32_t clock = (uint32_t)args[0];
    // Only CLOCK_REALTIME is set (the others have no clock_set); CPU clocks neither.
    if (clock != KERNEL_CLOCK_REALTIME) return -LINUX_EINVAL;
    int64_t time[2];
    if (guest_copy_in(task->process->memory, args[1], time, sizeof(time))) return -LINUX_EFAULT;
    return set_time_of_day(task, time, NULL);
}

int64_t kernel_settimeofday_guest(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int64_t time[2];
    int32_t zone[2];
    if (args[0]) {
        if (guest_copy_in(memory, args[0], time, sizeof(time))) return -LINUX_EFAULT;
        if (time[0] < 0 || time[1] < 0 || time[1] >= NS_PER_SECOND_ / NS_PER_MICROSECOND) return -LINUX_EINVAL;
        time[1] *= NS_PER_MICROSECOND;
    }
    if (args[1] && guest_copy_in(memory, args[1], zone, sizeof(zone))) return -LINUX_EFAULT;
    return set_time_of_day(task, args[0] ? time : NULL, args[1] ? zone : NULL);
}


int64_t kernel_clock_offset_ns(void) { return atomic_load_explicit(&offset, memory_order_relaxed); }

void kernel_clock_set_offset_ns(int64_t value) { atomic_store_explicit(&offset, value, memory_order_relaxed); }

uint64_t kernel_clock_host_cntvct(void) {
#if defined(__aarch64__)
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

int64_t kernel_clock_cntvct_offset(void) { return atomic_load_explicit(&cntvct_offset, memory_order_relaxed); }

void kernel_clock_set_cntvct_offset(int64_t value) { atomic_store_explicit(&cntvct_offset, value, memory_order_relaxed); }

uint64_t kernel_clock_cntvct(void) {
    uint64_t host = kernel_clock_host_cntvct();
    return host ? host + (uint64_t)kernel_clock_cntvct_offset() : 0;
}

void kernel_clock_join(KernelClockShare *share) {
    if (kernel_clock_published(share)) kernel_clock_set_offset_ns(atomic_load(&share->offset));
    if (share && atomic_load(&share->cntvct_state) == 2)
        kernel_clock_set_cntvct_offset(atomic_load(&share->cntvct_offset));
}

int kernel_clock_published(KernelClockShare *share) { return share && atomic_load(&share->state) == 2; }

void kernel_clock_restore(KernelClockShare *share, int64_t guest_ns) {
    int64_t offset = guest_ns - host_clock_monotonic_ns();
    if (share) {
        uint32_t none = 0;
        if (atomic_compare_exchange_strong(&share->state, &none, 1)) {
            atomic_store(&share->offset, offset);
            atomic_store(&share->state, 2);
        } else {
            // Another member is publishing: a store and a store, nothing that may block.
            while (atomic_load(&share->state) != 2) host_thread_yield();
            int64_t seen = atomic_load(&share->offset);
            while (seen < offset && !atomic_compare_exchange_weak(&share->offset, &seen, offset)) {
            }
            if (seen > offset) offset = seen;
        }
    }
    kernel_clock_set_offset_ns(offset);
}

void kernel_clock_restore_cntvct(KernelClockShare *share, uint64_t saved_cntvct) {
    uint64_t host = kernel_clock_host_cntvct();
    if (!host || !saved_cntvct) return;
    int64_t off = (int64_t)(saved_cntvct - host);
    if (share) {
        uint32_t none = 0;
        if (atomic_compare_exchange_strong(&share->cntvct_state, &none, 1)) {
            atomic_store(&share->cntvct_offset, off);
            atomic_store(&share->cntvct_state, 2);
        } else {
            while (atomic_load(&share->cntvct_state) != 2) host_thread_yield();
            int64_t seen = atomic_load(&share->cntvct_offset);
            while (seen < off && !atomic_compare_exchange_weak(&share->cntvct_offset, &seen, off)) {
            }
            if (seen > off) off = seen;
        }
    }
    kernel_clock_set_cntvct_offset(off);
}

int kernel_clock_is_monotonic(uint32_t clock) {
    return clock == KERNEL_CLOCK_MONOTONIC || clock == KERNEL_CLOCK_MONOTONIC_RAW ||
           clock == KERNEL_CLOCK_MONOTONIC_COARSE || clock == KERNEL_CLOCK_BOOTTIME;
}

enum { NS_PER_SECOND = 1000000000, CLOCK_RECHECK_NS = 100000000, LINUX_TIMER_ABSTIME = 1 };

int64_t kernel_clock_recheck_deadline_ns(int64_t target, int64_t now) {
    int64_t mono = kernel_clock_monotonic_ns();
    if (target <= now) return mono;
    uint64_t remaining = (uint64_t)target - (uint64_t)now;
    int64_t delay = remaining < CLOCK_RECHECK_NS ? (int64_t)remaining : CLOCK_RECHECK_NS;
    return mono > INT64_MAX - delay ? INT64_MAX : mono + delay;
}

static int64_t sleep_time_ns(KernelTimespec time) {
    if (time.sec > (INT64_MAX - time.nsec) / NS_PER_SECOND) return INT64_MAX;
    return time.sec * NS_PER_SECOND + time.nsec;
}

static int sleep_clock_now(KernelTask *task, uint32_t clock, int64_t *now) {
    if (clock == KERNEL_CLOCK_MONOTONIC) {
        *now = kernel_clock_monotonic_ns();
    } else if (clock == KERNEL_CLOCK_REALTIME) {
        *now = kernel_clock_realtime_ns();
    } else if (clock == KERNEL_CLOCK_TAI) {
        int64_t time[2];
        if (!host_clock_sample(KERNEL_CLOCK_TAI, 0, time))
            *now = sleep_time_ns((KernelTimespec){time[0], time[1]}) + realtime_offset();
        else
            *now = kernel_clock_realtime_ns();
    } else if (clock == KERNEL_CLOCK_PROCESS_CPUTIME_ID) {
        int64_t time[2];
        int error = kernel_cpu_clock(task, clock, 0, time);
        if (error == -LINUX_ENOSYS) error = host_clock_sample(clock, 0, time);
        if (error) return error;
        *now = sleep_time_ns((KernelTimespec){time[0], time[1]});
    } else {
        // BOOTTIME follows the same host clock as the guest's clock_gettime, including suspend.
        int64_t time[2];
        int error = host_clock_sample(clock, 0, time);
        if (error) return error;
        *now = sleep_time_ns((KernelTimespec){time[0], time[1]}) + clock_offset(clock);
    }
    return 0;
}

// Sleeps until the guest's monotonic clock reads `deadline`, or a signal the thread takes: 0 at the
// deadline (or a little before: the caller looks at its clock again), -EINTR for a signal. Through
// the host's own timed sleep where it has one (HostThread.sleep_until: a timer as precise as the
// host's), else on a blocker that kernel_signal_post interrupts.
static int sleep_once(KernelTask *task, KernelThreadBlocker *blocker, int64_t deadline) {
    const Host *host = task->process->host;
    if (host && host->thread && host->thread->sleep_until) {
        if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
        int result = host->thread->sleep_until(task, deadline);
        // The host's sleep ends for any interrupt; only a signal this thread takes ends the call.
        if (result == -LINUX_EINTR && !kernel_signal_deliverable(task)) result = 0;
        return result;
    }
    int result = kernel_blocker_wait_interruptible(blocker, deadline);
    return result == -LINUX_ETIMEDOUT ? 0 : result;
}

// A sleep's `result`: with EINTR, the time left of it (target - now) goes to `remainder`.
static int64_t interrupted(const GuestMemory *memory, int result, int64_t target, int64_t now, uint64_t remainder) {
    if (result == -LINUX_EINTR && remainder) {
        uint64_t left = (uint64_t)target - (uint64_t)now;
        KernelTimespec remaining = {.sec = (int64_t)(left / NS_PER_SECOND), .nsec = (int64_t)(left % NS_PER_SECOND)};
        if (guest_copy_out(memory, remainder, &remaining, sizeof(remaining))) return -LINUX_EFAULT;
    }
    return result;
}

static int64_t sleep_guest(KernelTask *task, uint32_t clock, int absolute, uint64_t request, uint64_t remainder) {
    const GuestMemory *memory = task->process->memory;
    KernelTimespec time;
    if (guest_copy_in(memory, request, &time, sizeof(time))) return -LINUX_EFAULT;
    if (time.sec < 0 || time.nsec < 0 || time.nsec >= NS_PER_SECOND) return -LINUX_EINVAL;
    int64_t target = sleep_time_ns(time);
    if (!absolute && !target) return 0;
    if (absolute) remainder = 0;
    else if (clock == KERNEL_CLOCK_REALTIME || clock == KERNEL_CLOCK_TAI) clock = KERNEL_CLOCK_MONOTONIC;

    int64_t now;
    int result = sleep_clock_now(task, clock, &now);
    if (result) return result;
    if (!absolute) target = now > INT64_MAX - target ? INT64_MAX : now + target;
    // Where the call may, it parks (core/event/park.h): a relative sleep ends when it first would
    // have, however often it runs again (as Linux's restart_block). An absolute one on a clock
    // other than the monotonic one looks again now and then, since that clock may be set.
    int parking = kernel_park_may(task);
    if (parking && !absolute) target = kernel_park_fixed(task, target);
    if (now >= target) return 0;
    if (parking) {
        kernel_blocker_reset(kernel_park_blocker(task));
        int64_t deadline = clock == KERNEL_CLOCK_MONOTONIC ? target : kernel_clock_recheck_deadline_ns(target, now);
        int64_t parked = kernel_park_hold(task, 0, 0, NULL, deadline);
        if (parked == KERNEL_PARK) return KERNEL_PARK;
        return interrupted(memory, (int)parked, target, now, remainder);
    }

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_block_begin(task);
    for (;;) {
        int64_t deadline = clock == KERNEL_CLOCK_MONOTONIC ? target : kernel_clock_recheck_deadline_ns(target, now);
        result = sleep_once(task, &blocker, deadline);
        int error = sleep_clock_now(task, clock, &now);
        // The time is up: the sleep is over, whatever ended the wait, as Linux's hrtimer sleep that
        // a signal finds expired returns 0. Otherwise a signal leaves target - now, more than zero.
        if (error || now >= target) {
            result = error;
            break;
        }
        if (result) break;
    }
    kernel_block_end(task);
    kernel_blocker_destroy(&blocker);
    return interrupted(memory, result, target, now, remainder);
}

int64_t kernel_nanosleep_guest(KernelTask *task, uint64_t request, uint64_t remainder) {
    return sleep_guest(task, KERNEL_CLOCK_MONOTONIC, 0, request, remainder);
}

int64_t kernel_clock_nanosleep_guest(KernelTask *task, const uint64_t args[4]) {
    uint32_t clock = (uint32_t)args[0];
    switch (clock) {
    // Linux's alarm_timer_nsleep, on its base clock.
    case KERNEL_CLOCK_REALTIME_ALARM:
    case KERNEL_CLOCK_BOOTTIME_ALARM:
        if (args[1] & ~(uint64_t)LINUX_TIMER_ABSTIME) return -LINUX_EINVAL;
        if (!kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_WAKE_ALARM)) return -LINUX_EPERM;
        return sleep_guest(task, alarm_base(clock), (args[1] & LINUX_TIMER_ABSTIME) != 0, args[2], args[3]);
    case KERNEL_CLOCK_MONOTONIC:
    case KERNEL_CLOCK_REALTIME:
    case KERNEL_CLOCK_BOOTTIME:
    case KERNEL_CLOCK_TAI:
    case KERNEL_CLOCK_PROCESS_CPUTIME_ID:
        return sleep_guest(task, clock, (args[1] & LINUX_TIMER_ABSTIME) != 0, args[2], args[3]);
    // The clocks Linux cannot sleep on (no nsleep).
    case KERNEL_CLOCK_THREAD_CPUTIME_ID:
    case KERNEL_CLOCK_MONOTONIC_RAW:
    case KERNEL_CLOCK_MONOTONIC_COARSE:
    case KERNEL_CLOCK_REALTIME_COARSE:
        return -LINUX_EOPNOTSUPP;
    default:
        return -LINUX_EINVAL;
    }
}

static KernelTimeval timeval_of(uint64_t ns) {
    return (KernelTimeval){(int64_t)(ns / NS_PER_SECOND), (int64_t)(ns % NS_PER_SECOND / 1000)};
}

// The host's usage, with the process's own CPU times where core counts them.
static KernelCpuTime thread_used(KernelTask *task);

static int own_usage(KernelTask *task, KernelHostUsage usage, int32_t who, KernelRusage *out) {
    int error = usage(task, who, out);
    KernelCpuTime cpu;
    if (who == KERNEL_RUSAGE_THREAD && task->cpu_sliced && error == -LINUX_ENOSYS) error = 0;
    if (!error && who == KERNEL_RUSAGE_THREAD && task->cpu_sliced) {
        kernel_cpu_lock(task->process);
        cpu = thread_used(task);
        kernel_cpu_unlock(task->process);
        out->utime = timeval_of(cpu.user_ns);
        out->stime = timeval_of(cpu.system_ns);
    } else if (!error && who == KERNEL_RUSAGE_SELF && !kernel_process_cpu(task->process, &cpu)) {
        out->utime = timeval_of(cpu.user_ns);
        out->stime = timeval_of(cpu.system_ns);
    }
    return error;
}

int64_t kernel_getrusage_guest(KernelTask *task, KernelHostUsage usage, int32_t who, uint64_t address) {
    if (who != KERNEL_RUSAGE_SELF && who != KERNEL_RUSAGE_CHILDREN && who != KERNEL_RUSAGE_THREAD)
        return -LINUX_EINVAL;
    if (!usage) return -LINUX_ENOSYS;
    KernelRusage out = {0};
    int error = own_usage(task, usage, who, &out);
    if (error) return error;
    return guest_copy_out(task->process->memory, address, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
}

static int64_t clock_ticks(KernelTimeval time) { return time.sec * KERNEL_USER_HZ + time.usec / (1000000 / KERNEL_USER_HZ); }

int64_t kernel_times_guest(KernelTask *task, KernelHostUsage usage, uint64_t address) {
    if (address) {
        if (!usage) return -LINUX_ENOSYS;
        KernelRusage self = {0}, children = {0};
        int error = own_usage(task, usage, KERNEL_RUSAGE_SELF, &self);
        if (!error) error = usage(task, KERNEL_RUSAGE_CHILDREN, &children);
        if (error) return error;
        // struct tms: tms_utime, tms_stime, tms_cutime, tms_cstime, each a clock_t (long).
        const int64_t tms[4] = {clock_ticks(self.utime), clock_ticks(self.stime), clock_ticks(children.utime),
                                clock_ticks(children.stime)};
        if (guest_copy_out(task->process->memory, address, tms, sizeof(tms))) return -LINUX_EFAULT;
    }
    // Linux's is its jiffies since an arbitrary point; the guest's monotonic clock in ticks.
    return kernel_clock_monotonic_ns() / (1000000000 / KERNEL_USER_HZ);
}

// ---- A process's CPU time ------------------------------------------------------------------------

void kernel_cpu_lock(KernelProcess *process) {
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&process->cpu_lock, &idle, 1, memory_order_acquire,
                                                  memory_order_relaxed))
        idle = 0;
}

void kernel_cpu_unlock(KernelProcess *process) { atomic_store_explicit(&process->cpu_lock, 0, memory_order_release); }

static int (*cpu_sampler(const KernelProcess *process))(KernelTask *, uint64_t *, uint64_t *) {
    const Host *host = process->host;
    return host && host->thread ? host->thread->cpu_time : NULL;
}

// What `task`'s host thread has used in all: 0 where the host cannot tell.
static KernelCpuTime thread_cpu(KernelTask *task) {
    int (*sample)(KernelTask *, uint64_t *, uint64_t *) = cpu_sampler(task->process);
    KernelCpuTime time = {0, 0};
    if (sample && sample(task, &time.user_ns, &time.system_ns)) time = (KernelCpuTime){0, 0};
    return time;
}

// What `task` used since it joined its process.
static KernelCpuTime thread_used(KernelTask *task) {
    KernelCpuTime used = task->cpu_total;
    if (task->cpu_sliced && !task->cpu_worker) return used;
    KernelCpuTime now = thread_cpu(task);
    if (now.user_ns > task->cpu_base.user_ns) used.user_ns += now.user_ns - task->cpu_base.user_ns;
    if (now.system_ns > task->cpu_base.system_ns) used.system_ns += now.system_ns - task->cpu_base.system_ns;
    return used;
}

void kernel_cpu_join(KernelTask *task) {
    KernelSched *sched = task->process->mn_sched;
    task->cpu_sliced = sched && sched->host && sched->host->cpu_worker;
    task->cpu_total = (KernelCpuTime){0};
    // A vfork switches processes from inside the current dispatch.
    task->cpu_worker = task->cpu_sliced && task->sched ? sched->host->cpu_worker() : 0;
    task->cpu_base = task->cpu_sliced && !task->cpu_worker ? (KernelCpuTime){0} : thread_cpu(task);
}

// Readers of a live thread and transfers to cpu_ended hold the same lock.
// Once the handle is withdrawn, reading a parked thread needs no host call.
void kernel_cpu_slice_begin(KernelTask *task, uintptr_t worker) {
    kernel_cpu_lock(task->process);
    task->cpu_sliced = 1;
    task->cpu_worker = worker;
    task->cpu_base = thread_cpu(task);
    kernel_cpu_unlock(task->process);
}

// Only the running task calls this. Other threads can sample but not
// change its baseline while it owns the worker.
uint64_t kernel_cpu_slice_used(KernelTask *task) {
    KernelCpuTime used = thread_used(task);
    return (used.user_ns - task->cpu_total.user_ns) + (used.system_ns - task->cpu_total.system_ns);
}

uint64_t kernel_cpu_slice_end(KernelTask *task) {
    kernel_cpu_lock(task->process);
    KernelCpuTime old = task->cpu_total;
    KernelCpuTime used = thread_used(task);
    task->cpu_total = used;
    task->cpu_worker = 0;
    kernel_cpu_unlock(task->process);
    return (used.user_ns - old.user_ns) + (used.system_ns - old.system_ns);
}

void kernel_cpu_leave(KernelTask *task) {
    KernelCpuTime used = thread_used(task);
    task->cpu_worker = 0;
    task->process->cpu_ended.user_ns += used.user_ns;
    task->process->cpu_ended.system_ns += used.system_ns;
}

void kernel_cpu_forked(KernelProcess *process) {
    // Alone in the host process the fork made: a lock another thread held as it forked is no one's.
    process->cpu_ended = (KernelCpuTime){0, 0};
    atomic_store_explicit(&process->cpu_lock, 0, memory_order_release);
}

void kernel_cpu_carry(KernelProcess *to, KernelProcess *from) {
    KernelCpuTime used;
    if (kernel_process_cpu(from, &used)) return;
    kernel_cpu_lock(to);
    to->cpu_ended.user_ns += used.user_ns;
    to->cpu_ended.system_ns += used.system_ns;
    kernel_cpu_unlock(to);
}

int kernel_process_cpu(KernelProcess *process, KernelCpuTime *out) {
    if (!cpu_sampler(process)) return -LINUX_ENOSYS;
    kernel_cpu_lock(process);
    *out = process->cpu_ended;
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        KernelCpuTime used = thread_used(task);
        out->user_ns += used.user_ns;
        out->system_ns += used.system_ns;
    }
    kernel_cpu_unlock(process);
    return 0;
}

int kernel_process_task_cpu(KernelProcess *process, int32_t tid, KernelCpuTime *out) {
    if (!cpu_sampler(process)) return -LINUX_ENOSYS;
    kernel_cpu_lock(process);
    int found = 0;
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        if (task->tid == tid) {
            *out = thread_used(task);
            found = 1;
            break;
        }
    }
    kernel_cpu_unlock(process);
    return found ? 0 : -LINUX_ENOENT;
}

// Linux's CPU clock ids (include/linux/posix-timers.h): a negative id is ~pid << 3, its low bits the
// kind (PROF: user and system, VIRT: user, SCHED: all the thread ran) and whether it is a thread's.
enum { CPUCLOCK_PROF = 0, CPUCLOCK_VIRT = 1, CPUCLOCK_SCHED = 2, CPUCLOCK_KIND = 3, CPUCLOCK_PERTHREAD = 4 };

static uint64_t clock_kind_ns(KernelCpuTime time, unsigned kind) {
    return kind == CPUCLOCK_VIRT ? time.user_ns : time.user_ns + time.system_ns;
}

int kernel_cpu_clock(KernelTask *task, uint32_t clock, int resolution, int64_t value[2]) {
    KernelProcess *process = task->process;
    // An id of no kind is no clock, on every host: decided before any host's sampler is asked.
    if ((int32_t)clock < 0 && (clock & CPUCLOCK_KIND) == CPUCLOCK_KIND) return -LINUX_EINVAL;
    if (!cpu_sampler(process)) return -LINUX_ENOSYS;
    unsigned kind = CPUCLOCK_SCHED;
    int32_t id = (int32_t)clock, target = 0, thread = 0;
    if (clock == KERNEL_CLOCK_PROCESS_CPUTIME_ID) {
        target = process->pid;
    } else if (clock == KERNEL_CLOCK_THREAD_CPUTIME_ID && task->cpu_sliced) {
        thread = 1;
        target = task->tid;
    } else if (id < 0) {
        kind = clock & CPUCLOCK_KIND;
        thread = (clock & CPUCLOCK_PERTHREAD) != 0;
        target = ~(id >> 3);
        // The calling thread's (0) is the host's own clock of it.
        if (thread && !target && task->cpu_sliced) target = task->tid;
        if (thread && !target) return -LINUX_ENOSYS;
        if (!thread && !target) target = process->pid;
    } else {
        return -LINUX_ENOSYS;
    }
    KernelCpuTime time = {0, 0};
    if (!thread) {
        if (target != process->pid) return -LINUX_ENOSYS; // another process's: the host's to answer
        if (!resolution && kernel_process_cpu(process, &time)) return -LINUX_ENOSYS;
    } else {
        // One of the process's threads, by its tid (the list's lock keeps it there meanwhile): its
        // clock counts from the thread's start, as the host's of its thread does.
        int found = 0;
        kernel_cpu_lock(process);
        for (KernelTask *other = process->tasks; other && !found; other = other->next_task)
            if (other->tid == target) {
                found = 1;
                if (!resolution) time = other->cpu_sliced ? thread_used(other) : thread_cpu(other);
            }
        kernel_cpu_unlock(process);
        if (!found) return -LINUX_ENOSYS;
    }
    if (resolution) {
        value[0] = 0;
        value[1] = 1;
        return 0;
    }
    uint64_t ns = clock_kind_ns(time, kind);
    value[0] = (int64_t)(ns / NS_PER_SECOND);
    value[1] = (int64_t)(ns % NS_PER_SECOND);
    return 0;
}

int64_t kernel_clock_call(KernelTask *task, KernelClockCall call, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int timespec = call == KERNEL_CLOCK_GETTIME || call == KERNEL_CLOCK_GETRES;
    uint32_t clock = timespec ? alarm_base((uint32_t)args[0]) : KERNEL_CLOCK_REALTIME; // time, gettimeofday
    int resolution = call == KERNEL_CLOCK_GETRES;
    int64_t value[2];
    int error = timespec ? kernel_cpu_clock(task, clock, resolution, value) : -LINUX_ENOSYS;
    if (error == -LINUX_ENOSYS) {
        // The calling thread's CPU clock (pthread_getcpuclockid of itself) is the host's of it.
        if ((int32_t)clock < 0 && (clock & 4) && !~((int32_t)clock >> 3)) clock = KERNEL_CLOCK_THREAD_CPUTIME_ID;
        error = host_clock_sample(clock, resolution, value);
        if (error == -LINUX_EINVAL && clock == KERNEL_CLOCK_TAI)
            error = host_clock_sample(KERNEL_CLOCK_REALTIME, resolution, value);
        if (!error && !resolution && kernel_clock_is_monotonic(clock) && clock_offset(clock)) {
            // The host's own clock; the guest's runs ahead of it by the offset.
            int64_t ns = value[0] * NS_PER_SECOND + value[1] + clock_offset(clock);
            if (ns < 0) ns = 0; // the coarse clock can predate the first tick
            value[0] = ns / NS_PER_SECOND;
            value[1] = ns % NS_PER_SECOND;
        } else if (!error && !resolution && is_wall_clock(clock) && realtime_offset()) {
            // The host's wall clock; the instance's is apart from it by what the guest set.
            int64_t ns = value[0] * NS_PER_SECOND + value[1] + realtime_offset();
            value[0] = ns / NS_PER_SECOND;
            value[1] = ns % NS_PER_SECOND;
            if (value[1] < 0) value[0] -= 1, value[1] += NS_PER_SECOND;
        }
    }
    if (error) return error;
    uint64_t output = timespec ? args[1] : args[0];
    size_t bytes = call == KERNEL_TIME ? sizeof(value[0]) : sizeof(value);
    if (call == KERNEL_GETTIMEOFDAY) value[1] /= 1000;
    uint64_t zone = call == KERNEL_GETTIMEOFDAY ? args[1] : 0;
    const int32_t sys_tz[2] = {atomic_load(&wall->tz_minuteswest), atomic_load(&wall->tz_dsttime)};
    // clock_getres(clock, NULL) only checks the clock; clock_gettime needs somewhere to write.
    if ((output || call == KERNEL_CLOCK_GETTIME) && guest_copy_out(memory, output, value, bytes)) return -LINUX_EFAULT;
    if (zone && guest_copy_out(memory, zone, sys_tz, sizeof(sys_tz))) return -LINUX_EFAULT;
    return call == KERNEL_TIME ? value[0] : 0;
}
