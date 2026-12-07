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

int64_t kernel_getrusage_guest(KernelTask *task, KernelHostUsage usage, int32_t who, uint64_t address) {
    if (who != KERNEL_RUSAGE_SELF && who != KERNEL_RUSAGE_CHILDREN && who != KERNEL_RUSAGE_THREAD)
        return -LINUX_EINVAL;
    if (!usage) return -LINUX_ENOSYS;
    KernelRusage out = {0};
    int error = usage(task, who, &out);
    if (error) return error;
    return guest_copy_out(task->process->memory, address, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
}

enum { USER_HZ = 100 };

static int64_t clock_ticks(KernelTimeval time) { return time.sec * USER_HZ + time.usec / (1000000 / USER_HZ); }

int64_t kernel_times_guest(KernelTask *task, KernelHostUsage usage, uint64_t address) {
    if (address) {
        if (!usage) return -LINUX_ENOSYS;
        KernelRusage self = {0}, children = {0};
        int error = usage(task, KERNEL_RUSAGE_SELF, &self);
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
