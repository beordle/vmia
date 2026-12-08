// The guest's clocks (core/task/clock.h).

#include "core/task/clock.h"
#include "core/linux_errno.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/task/task.h"

#include <stdatomic.h>

static _Atomic int64_t offset;

int64_t kernel_clock_monotonic_ns(void) {
    return host_clock_monotonic_ns() + atomic_load_explicit(&offset, memory_order_relaxed);
}

int64_t kernel_clock_realtime_ns(void) { return host_clock_realtime_ns(); }

int64_t kernel_clock_offset_ns(void) { return atomic_load_explicit(&offset, memory_order_relaxed); }

void kernel_clock_set_offset_ns(int64_t value) { atomic_store_explicit(&offset, value, memory_order_relaxed); }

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

static int sleep_clock_now(uint32_t clock, KernelClockSample sample, int64_t *now) {
    if (clock == KERNEL_CLOCK_MONOTONIC) {
        *now = kernel_clock_monotonic_ns();
    } else if (clock == KERNEL_CLOCK_REALTIME) {
        *now = kernel_clock_realtime_ns();
    } else {
        // BOOTTIME follows the same host clock as the guest's clock_gettime, including suspend.
        int64_t time[2];
        int error = sample(clock, 0, time);
        if (error) return error;
        *now = sleep_time_ns((KernelTimespec){time[0], time[1]}) + kernel_clock_offset_ns();
    }
    return 0;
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

static int64_t sleep_guest(KernelTask *task, uint32_t clock, int absolute, uint64_t request, uint64_t remainder,
                           KernelClockSample sample) {
    const GuestMemory *memory = task->process->memory;
    KernelTimespec time;
    if (guest_copy_in(memory, request, &time, sizeof(time))) return -LINUX_EFAULT;
    if (time.sec < 0 || time.nsec < 0 || time.nsec >= NS_PER_SECOND) return -LINUX_EINVAL;
    int64_t target = sleep_time_ns(time);
    if (!absolute && !target) return 0;
    if (absolute) remainder = 0;
    else if (clock == KERNEL_CLOCK_REALTIME) clock = KERNEL_CLOCK_MONOTONIC;

    int64_t now;
    int result = sleep_clock_now(clock, sample, &now);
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
    do {
        int64_t deadline = clock == KERNEL_CLOCK_MONOTONIC ? target : kernel_clock_recheck_deadline_ns(target, now);
        result = kernel_blocker_wait_interruptible(&blocker, deadline);
        if (result != -LINUX_ETIMEDOUT && result != -LINUX_EINTR) break;
        int error = sleep_clock_now(clock, sample, &now);
        if (error || now >= target) {
            result = error;
            break;
        }
    } while (result == -LINUX_ETIMEDOUT);
    kernel_block_end(task);
    kernel_blocker_destroy(&blocker);
    return interrupted(memory, result, target, now, remainder);
}

int64_t kernel_nanosleep_guest(KernelTask *task, uint64_t request, uint64_t remainder) {
    return sleep_guest(task, KERNEL_CLOCK_MONOTONIC, 0, request, remainder, NULL);
}

int64_t kernel_clock_nanosleep_guest(KernelTask *task, const uint64_t args[4], KernelClockSample sample) {
    uint32_t clock = (uint32_t)args[0];
    switch (clock) {
    case KERNEL_CLOCK_MONOTONIC:
    case KERNEL_CLOCK_REALTIME:
    case KERNEL_CLOCK_BOOTTIME:
        return sleep_guest(task, clock, (args[1] & LINUX_TIMER_ABSTIME) != 0, args[2], args[3], sample);
    case KERNEL_CLOCK_PROCESS_CPUTIME_ID:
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
static int own_usage(KernelTask *task, KernelHostUsage usage, int32_t who, KernelRusage *out) {
    int error = usage(task, who, out);
    KernelCpuTime cpu;
    if (!error && who == KERNEL_RUSAGE_SELF && !kernel_process_cpu(task->process, &cpu)) {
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

enum { USER_HZ = 100 };

static int64_t clock_ticks(KernelTimeval time) { return time.sec * USER_HZ + time.usec / (1000000 / USER_HZ); }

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
    return kernel_clock_monotonic_ns() / (1000000000 / USER_HZ);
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
    KernelCpuTime now = thread_cpu(task), used = {0, 0};
    if (now.user_ns > task->cpu_base.user_ns) used.user_ns = now.user_ns - task->cpu_base.user_ns;
    if (now.system_ns > task->cpu_base.system_ns) used.system_ns = now.system_ns - task->cpu_base.system_ns;
    return used;
}

void kernel_cpu_join(KernelTask *task) { task->cpu_base = thread_cpu(task); }

void kernel_cpu_leave(KernelTask *task) {
    KernelCpuTime used = thread_used(task);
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

// Linux's CPU clock ids (include/linux/posix-timers.h): a negative id is ~pid << 3, its low bits the
// kind (PROF: user and system, VIRT: user, SCHED: all the thread ran) and whether it is a thread's.
enum { CPUCLOCK_PROF = 0, CPUCLOCK_VIRT = 1, CPUCLOCK_SCHED = 2, CPUCLOCK_KIND = 3, CPUCLOCK_PERTHREAD = 4 };

static uint64_t clock_kind_ns(KernelCpuTime time, unsigned kind) {
    return kind == CPUCLOCK_VIRT ? time.user_ns : time.user_ns + time.system_ns;
}

int kernel_cpu_clock(KernelTask *task, uint32_t clock, int resolution, int64_t value[2]) {
    KernelProcess *process = task->process;
    if (!cpu_sampler(process)) return -LINUX_ENOSYS;
    unsigned kind = CPUCLOCK_SCHED;
    int32_t id = (int32_t)clock, target = 0, thread = 0;
    if (clock == KERNEL_CLOCK_PROCESS_CPUTIME_ID) {
        target = process->pid;
    } else if (id < 0) {
        kind = clock & CPUCLOCK_KIND;
        thread = (clock & CPUCLOCK_PERTHREAD) != 0;
        target = ~(id >> 3);
        if (kind == CPUCLOCK_KIND) return -LINUX_EINVAL;
        // The calling thread's (0) is the host's own clock of it.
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
                if (!resolution) time = thread_cpu(other);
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
