// A process's timers (core/task/timer.h, refactor/31-timers.md).

#include "core/task/timer.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "core/sched/sched.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/task/signal.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    NS_PER_SECOND = 1000000000,
    NS_PER_MICROSECOND = 1000,
    ITIMER_REAL_ = 0,
    ITIMER_PROF_ = 2,
    SIGALRM_ = 14,
    TIMER_ABSTIME_ = 1,
    // struct sigevent's sigev_notify.
    SIGEV_SIGNAL_ = 0,
    SIGEV_NONE_ = 1,
    SIGEV_THREAD_ = 2,
    SIGEV_THREAD_ID_ = 4,
    // The clocks a POSIX timer may run on besides those of clock.h.
    CLOCK_REALTIME_ALARM_ = 8,
    CLOCK_BOOTTIME_ALARM_ = 9,
    // The most expiries one pass of the timer thread posts before it looks again.
    FIRING_BATCH = 16,
    TIMER_OVERRUN_MAX = 0x7fffffff, // DELAYTIMER_MAX
    TIMER_WORDS = KERNEL_TIMERS_MAX / 64,
};

typedef struct {
    uint8_t used;
    uint8_t notify;  // SIGEV_SIGNAL_, SIGEV_NONE_ or SIGEV_THREAD_ID_
    uint8_t queued;  // its signal is posted and not taken yet
    uint32_t clock;  // KERNEL_CLOCK_REALTIME, or the monotonic clock (MONOTONIC, BOOTTIME)
    int32_t signo, tid;
    uint64_t value;  // si_value
    int64_t expires; // the next expiry on its clock, in nanoseconds; 0: not running
    int64_t interval;
    uint64_t overrun;      // expiries missed since its signal was posted
    uint32_t last_overrun; // what the last signal taken carried (timer_getoverrun)
    // Counts its settings (set, stopped, deleted): an expiry taken out under one is not posted
    // under the next, as Linux posts under the timer's own lock.
    uint32_t arming;
} Timer;

// What drives the timers is the process's scheduler where it has one (KernelProcess.sched, M:1): an
// entry of its time queue at the earliest expiry, which posts what expired between two slices.
// Elsewhere (1:1) it is a thread of the kernel's own (HostThread.start), which sleeps until then.
// Either does the same (post_due_locked); only how it waits differs.
struct KernelTimers {
    KernelMutex lock; // after the SIGNAL locks: the timer thread never holds it while it takes them
    KernelCond changed;
    KernelCond ended;   // the timer thread ended (kernel_timers_end waits for it)
    KernelTask service; // the timer thread's, which its locks are taken for
    int thread;         // the timer thread runs
    int stopping;
    KernelSched *sched;   // M:1: the scheduler whose time queue holds `due`; NULL: the thread
    KernelSchedTimer due; // M:1: at the earliest expiry
    Timer real;         // ITIMER_REAL: SIGALRM to the process, on the monotonic clock
    uint64_t used_mask[TIMER_WORDS];
    uint64_t armed_mask[TIMER_WORDS];
    uint32_t armed_realtime;
    Timer posix[KERNEL_TIMERS_MAX];
};

static void timer_set_armed(KernelTimers *timers, int32_t id, int armed) {
    if (id < 0) return;
    unsigned word = (unsigned)id >> 6;
    uint64_t bit = UINT64_C(1) << ((unsigned)id & 63u);
    int was = (timers->armed_mask[word] & bit) != 0;
    if (armed == was) return;
    if (armed) {
        timers->armed_mask[word] |= bit;
        if (timers->posix[id].clock == KERNEL_CLOCK_REALTIME) ++timers->armed_realtime;
    } else {
        timers->armed_mask[word] &= ~bit;
        if (timers->posix[id].clock == KERNEL_CLOCK_REALTIME && timers->armed_realtime) --timers->armed_realtime;
    }
}

// An expiry the timer thread posts once it lets go of the lock.
typedef struct {
    LinuxSignalfdSiginfo info;
    int32_t tid;   // the thread it is for (SIGEV_THREAD_ID), or 0 for the process
    int32_t timer; // the POSIX timer's id, or -1 for ITIMER_REAL
    uint32_t arming; // the timer's setting it expired under
} Firing;

static int64_t clock_now(uint32_t clock) {
    return clock == KERNEL_CLOCK_REALTIME ? kernel_clock_realtime_ns() : kernel_clock_monotonic_ns();
}

static int64_t add_saturated(int64_t a, int64_t b) { return a > INT64_MAX - b ? INT64_MAX : a + b; }

// ---- The process's timers ------------------------------------------------------------------------

// Whether the process may have timers: one whose host starts threads.
static int may_have_timers(const KernelProcess *process) { return process->host != NULL; }

static KernelTimers *timers_of(KernelProcess *process) {
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (timers) return timers;
    timers = calloc(1, sizeof(*timers));
    if (!timers) return NULL;
    kernel_mutex_init(&timers->lock);
    kernel_cond_init(&timers->changed);
    kernel_cond_init(&timers->ended);
    timers->service.process = process;
    timers->sched = process->sched;
    KernelTimers *expected = NULL;
    if (!__atomic_compare_exchange_n(&process->timers, &expected, timers, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        kernel_cond_destroy(&timers->ended);
        kernel_cond_destroy(&timers->changed);
        kernel_mutex_destroy(&timers->lock);
        free(timers);
        return expected;
    }
    return timers;
}

static void timer_main(void *argument);
static void timers_due(KernelSchedTimer *entry);

// A timer runs now: what drives the timers looks again (the time queue's entry is due at once; the
// timer thread is woken, and starts if it is not running). Under the lock. 0, or a negative Linux
// errno when the host starts no thread.
static int rearm_locked(KernelTimers *timers) {
    if (timers->sched) {
        timers->stopping = 0;
        kernel_sched_timer_add(timers->sched, &timers->due, kernel_clock_monotonic_ns(), timers_due);
        return 0;
    }
    if (!timers->thread) {
        const HostThread *host = timers->service.process->host ? timers->service.process->host->thread : NULL;
        if (!host || !host->start) return -LINUX_ENOSYS;
        timers->thread = 1;
        timers->stopping = 0;
        int error = host->start(timer_main, timers);
        if (error) {
            timers->thread = 0;
            return error;
        }
    }
    kernel_cond_signal(&timers->changed);
    return 0;
}

// ---- Expiry --------------------------------------------------------------------------------------

// A periodic timer due at `now` moves on to its first expiry after `now`: the periods it passes,
// the one due among them.
static uint64_t forward(Timer *timer, int64_t now) {
    uint64_t periods = (uint64_t)(now - timer->expires) / (uint64_t)timer->interval + 1;
    int64_t step = periods > (uint64_t)(INT64_MAX / timer->interval) ? INT64_MAX : (int64_t)periods * timer->interval;
    timer->expires = add_saturated(timer->expires, step);
    return periods;
}

// Adds `count` expiries to what its next signal carries, up to DELAYTIMER_MAX.
static void count_overruns(Timer *timer, uint64_t count) {
    timer->overrun = count > TIMER_OVERRUN_MAX - timer->overrun ? TIMER_OVERRUN_MAX : timer->overrun + count;
}

// Timer `timer` (id `id`, -1 for ITIMER_REAL) is due at `now`: the next expiry, and what to post
// (*firing; 0 when nothing is to be posted). As Linux's hrtimer_forward, a periodic timer skips
// the periods it missed and counts them as overruns.
static int expire(KernelTimers *timers, Timer *timer, int32_t id, int64_t now, Firing *firing) {
    uint64_t missed = 0;
    if (timer->interval) {
        missed = forward(timer, now) - 1;
    } else {
        timer->expires = 0;
        timer_set_armed(timers, id, 0);
    }
    if (timer->notify == SIGEV_NONE_) return 0;
    if (id < 0) {
        *firing = (Firing){.info = {.ssi_signo = SIGALRM_, .ssi_code = LINUX_SI_KERNEL}, .timer = -1,
                           .arming = timer->arming};
        return 1;
    }
    // Its signal not taken yet: no second one (a real-time signal would queue), an overrun.
    if (timer->queued) {
        count_overruns(timer, 1 + missed);
        return 0;
    }
    timer->queued = 1;
    count_overruns(timer, missed);
    *firing = (Firing){.info = {.ssi_signo = (uint32_t)timer->signo, .ssi_code = LINUX_SI_TIMER, .ssi_tid = (uint32_t)id,
                                .ssi_int = (int32_t)timer->value, .ssi_ptr = timer->value,
                                .timer_arming = timer->arming},
                       .tid = timer->notify == SIGEV_THREAD_ID_ ? timer->tid : 0, .timer = id,
                       .arming = timer->arming};
    return 1;
}

static void check_timer_locked(KernelTimers *timers, Timer *timer, int32_t id, int64_t monotonic, int64_t realtime,
                               Firing *firings, size_t *count, int64_t *wait) {
    int realtime_clock = timer->clock == KERNEL_CLOCK_REALTIME;
    int64_t now = realtime_clock ? realtime : monotonic;
    if (now >= timer->expires && expire(timers, timer, id, now, &firings[*count])) ++*count;
    if (!timer->expires) return;
    // The realtime clock may be set meanwhile: a deadline on it is looked at again, as
    // clock_nanosleep looks (kernel_clock_recheck_deadline_ns).
    int64_t left = now >= timer->expires ? 0 : timer->expires - now;
    if (realtime_clock) left = kernel_clock_recheck_deadline_ns(timer->expires, now) - monotonic;
    if (*wait < 0 || left < *wait) *wait = left;
}

// The expiries due now into `firings` (at most FIRING_BATCH, *count of them), and how long the
// timer thread may sleep until the next one: nanoseconds, or -1 for no timer running. Under the
// lock.
static int64_t expire_locked(KernelTimers *timers, Firing *firings, size_t *count) {
    int64_t monotonic = kernel_clock_monotonic_ns();
    int64_t realtime = timers->armed_realtime ? kernel_clock_realtime_ns() : 0;
    int64_t wait = -1;
    *count = 0;
    if (timers->real.expires)
        check_timer_locked(timers, &timers->real, -1, monotonic, realtime, firings, count, &wait);
    for (unsigned w = 0; w < TIMER_WORDS && *count < FIRING_BATCH; ++w) {
        uint64_t bits = timers->armed_mask[w];
        while (bits && *count < FIRING_BATCH) {
            int32_t id = (int32_t)((w << 6) + (unsigned)__builtin_ctzll(bits));
            bits &= bits - 1;
            Timer *timer = &timers->posix[id];
            if (!timer->used || !timer->expires) continue;
            check_timer_locked(timers, timer, id, monotonic, realtime, firings, count, &wait);
        }
    }
    return *count == FIRING_BATCH ? 0 : wait;
}


static int pending_in(const KernelSignalQueue *queue, int signo) {
    return (kernel_signal_queue_pending(queue) & (UINT64_C(1) << (signo - 1))) != 0;
}

// Posts what expired, holding the process's SIGNAL locks as a system call would. Each is posted
// under the timers' lock, and only if its timer was not set again since it expired: a timer
// stopped or deleted meanwhile posts nothing.
static void post_all(KernelTimers *timers, const Firing *firings, size_t count) {
    KernelTask *self = &timers->service;
    KernelProcess *process = self->process;
    kernel_lock_acquire(self, KSYS_LOCK_SIGNAL);
    for (size_t index = 0; index < count; ++index) {
        const Firing *firing = &firings[index];
        int signo = (int)firing->info.ssi_signo;
        Timer *timer = firing->timer < 0 ? &timers->real : &timers->posix[firing->timer];
        kernel_mutex_lock(&timers->lock);
        if (timers->stopping || timer->arming != firing->arming) {
            kernel_mutex_unlock(&timers->lock);
            continue;
        }
        KernelTask *to = NULL;
        if (firing->tid) {
            for (KernelTask *task = process->tasks; task && !to; task = task->next_task)
                if (task->tid == firing->tid && !task->exiting) to = task;
        } else {
            to = kernel_signal_receiver(process, signo);
        }
        int pending = 0;
        if (to || !firing->tid) {
            kernel_signal_post(process, to, firing->tid ? HOST_SIGNAL_THREAD : HOST_SIGNAL_PROCESS, &firing->info);
            pending = pending_in(&process->shared_pending, signo) || (to && pending_in(&to->pending, signo));
        }
        // Dropped (ignored, its thread gone, no room): the timer may post again at its next expiry.
        if (!pending && firing->timer >= 0) timer->queued = 0;
        kernel_mutex_unlock(&timers->lock);
    }
    kernel_lock_release(self);
}

// Posts what expired until nothing more is due: how long until the next expiry, in nanoseconds,
// or -1 for no timer running (or the timers stopping). Under the lock, which it lets go of while
// it posts; with kernel_current the timers' own task.
static int64_t post_due_locked(KernelTimers *timers) {
    while (!timers->stopping) {
        Firing firings[FIRING_BATCH];
        size_t count;
        int64_t wait = expire_locked(timers, firings, &count);
        if (!count) return wait;
        kernel_mutex_unlock(&timers->lock);
        post_all(timers, firings, count);
        kernel_mutex_lock(&timers->lock);
    }
    return -1;
}

// The timer thread (1:1).
static void timer_main(void *argument) {
    KernelTimers *timers = argument;
    kernel_current = &timers->service;
    kernel_mutex_lock(&timers->lock);
    while (!timers->stopping) {
        int64_t wait = post_due_locked(timers);
        if (timers->stopping) break;
        if (wait < 0) kernel_cond_wait(&timers->changed, &timers->lock);
        else kernel_cond_wait_ns(&timers->changed, &timers->lock, wait ? wait : 1);
    }
    timers->thread = 0;
    kernel_cond_signal(&timers->ended); // its one waiter: kernel_timers_end
    kernel_mutex_unlock(&timers->lock);
}

// The time queue's entry (M:1), between two slices, when no thread holds a lock: what the timer
// thread does in one pass, then the entry again at the next expiry.
static void timers_due(KernelSchedTimer *entry) {
    KernelTimers *timers = (KernelTimers *)((char *)entry - offsetof(KernelTimers, due));
    KernelTask *caller = kernel_current;
    kernel_current = &timers->service;
    kernel_mutex_lock(&timers->lock);
    int64_t wait = post_due_locked(timers);
    if (wait >= 0) kernel_sched_timer_add(timers->sched, &timers->due, kernel_clock_monotonic_ns() + wait, timers_due);
    kernel_mutex_unlock(&timers->lock);
    kernel_current = caller;
}

// ---- What the guest reads and writes ---------------------------------------------------------

typedef struct {
    int64_t sec, usec;
} GuestTimeval;

typedef struct {
    GuestTimeval interval, value;
} GuestItimerval;

typedef struct {
    int64_t sec, nsec;
} GuestTimespec;

typedef struct {
    GuestTimespec interval, value;
} GuestItimerspec;

// struct sigevent: sigev_value, sigev_signo, sigev_notify, then the union whose first int is
// sigev_notify_thread_id; 64 bytes on x86-64 and aarch64.
typedef struct {
    uint64_t value;
    int32_t signo, notify, tid;
    int32_t pad[11];
} GuestSigevent;

static int64_t timespec_ns(GuestTimespec time) {
    return time.sec > (INT64_MAX - time.nsec) / NS_PER_SECOND ? INT64_MAX : time.sec * NS_PER_SECOND + time.nsec;
}

static GuestTimespec ns_timespec(int64_t ns) { return (GuestTimespec){ns / NS_PER_SECOND, ns % NS_PER_SECOND}; }

static int64_t timeval_ns(GuestTimeval time) {
    if (time.sec > (INT64_MAX - time.usec * NS_PER_MICROSECOND) / NS_PER_SECOND) return INT64_MAX;
    return time.sec * NS_PER_SECOND + time.usec * NS_PER_MICROSECOND;
}

static GuestTimeval ns_timeval(int64_t ns) {
    return (GuestTimeval){ns / NS_PER_SECOND, (ns % NS_PER_SECOND) / NS_PER_MICROSECOND};
}

// What is left of a running timer, as Linux reports it: a timer whose expiry passed and whose
// signal the timer thread has not posted yet has 1 ns left (common_timer_get); 0 for one stopped.
// A SIGEV_NONE timer posts nothing: its expiries are counted as it is looked at. Under the lock.
static int64_t remaining_locked(KernelTimers *timers, Timer *timer, int32_t id) {
    if (!timer->expires) return 0;
    int64_t now = clock_now(timer->clock);
    if (timer->notify == SIGEV_NONE_ && now >= timer->expires) {
        Firing unused;
        expire(timers, timer, id, now, &unused);
        if (!timer->expires) return 0;
    }
    return now >= timer->expires ? 1 : timer->expires - now;
}

// ---- ITIMER_REAL ---------------------------------------------------------------------------------

static void itimer_get_locked(KernelTimers *timers, GuestItimerval *out) {
    int64_t left = remaining_locked(timers, &timers->real, -1);
    // A running timer has a microsecond left at least (Linux's itimer_get_remtime).
    if (timers->real.expires && left < NS_PER_MICROSECOND) left = NS_PER_MICROSECOND;
    *out = (GuestItimerval){.interval = ns_timeval(timers->real.interval), .value = ns_timeval(left)};
}

static int itimer_set_locked(KernelTimers *timers, int64_t value, int64_t interval) {
    timers->real = (Timer){.clock = KERNEL_CLOCK_MONOTONIC, .notify = SIGEV_SIGNAL_, .signo = SIGALRM_,
                           .arming = timers->real.arming + 1};
    if (!value) return 0;
    timers->real.expires = add_saturated(kernel_clock_monotonic_ns(), value);
    timers->real.interval = interval;
    return rearm_locked(timers);
}

static int itimer_which(uint64_t which) {
    if (which > ITIMER_PROF_) return -LINUX_EINVAL;
    // ITIMER_VIRTUAL and ITIMER_PROF count CPU time (31-timers.md, 2.5): not yet.
    return which == ITIMER_REAL_ ? 0 : -LINUX_ENOSYS;
}

int64_t kernel_sys_getitimer(KernelTask *task, uint64_t which, uint64_t value) {
    int error = itimer_which(which);
    if (error) return error;
    KernelProcess *process = task->process;
    GuestItimerval current = {0};
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (timers) {
        kernel_mutex_lock(&timers->lock);
        itimer_get_locked(timers, &current);
        kernel_mutex_unlock(&timers->lock);
    }
    return guest_copy_out(process->memory, value, &current, sizeof(current)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sys_setitimer(KernelTask *task, uint64_t which, uint64_t value, uint64_t old) {
    int error = itimer_which(which);
    if (error) return error;
    KernelProcess *process = task->process;
    if (!may_have_timers(process)) return -LINUX_ENOSYS;
    GuestItimerval next = {0}; // a NULL value stops the timer, as Linux takes it
    if (value && guest_copy_in(process->memory, value, &next, sizeof(next))) return -LINUX_EFAULT;
    if (next.value.sec < 0 || next.value.usec < 0 || next.value.usec >= 1000000 || next.interval.sec < 0 ||
        next.interval.usec < 0 || next.interval.usec >= 1000000)
        return -LINUX_EINVAL;
    KernelTimers *timers = timers_of(process);
    if (!timers) return -LINUX_ENOMEM;
    GuestItimerval previous;
    kernel_mutex_lock(&timers->lock);
    if (old) itimer_get_locked(timers, &previous);
    error = itimer_set_locked(timers, timeval_ns(next.value), timeval_ns(next.interval));
    kernel_mutex_unlock(&timers->lock);
    if (error) return error;
    return old && guest_copy_out(process->memory, old, &previous, sizeof(previous)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sys_alarm(KernelTask *task, uint64_t seconds) {
    KernelProcess *process = task->process;
    if (!may_have_timers(process)) return -LINUX_ENOSYS;
    KernelTimers *timers = timers_of(process);
    if (!timers) return -LINUX_ENOMEM;
    GuestItimerval previous;
    kernel_mutex_lock(&timers->lock);
    itimer_get_locked(timers, &previous);
    int error = itimer_set_locked(timers, (int64_t)(uint32_t)seconds * NS_PER_SECOND, 0);
    kernel_mutex_unlock(&timers->lock);
    if (error) return error;
    // The seconds the old alarm had left, rounded to the nearest, and 1 rather than 0 for one that
    // had any (Linux's alarm_setitimer).
    int64_t left = previous.value.sec;
    if ((!left && previous.value.usec) || previous.value.usec >= 500000) ++left;
    return left;
}

// ---- POSIX timers --------------------------------------------------------------------------------

// The process's POSIX timer `argument`, under the lock taken; NULL (and no lock) for none. The id
// is a timer_t, an int: what the register holds above it is not the call's.
static Timer *posix_locked(KernelProcess *process, uint64_t argument, KernelTimers **out) {
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    uint32_t id = (uint32_t)argument;
    if (!timers || id >= KERNEL_TIMERS_MAX) return NULL;
    kernel_mutex_lock(&timers->lock);
    if (!timers->posix[id].used) {
        kernel_mutex_unlock(&timers->lock);
        return NULL;
    }
    *out = timers;
    return &timers->posix[id];
}

static int thread_of(const KernelProcess *process, int32_t tid) {
    for (const KernelTask *task = process->tasks; task; task = task->next_task)
        if (task->tid == tid && !task->exiting) return 1;
    return 0;
}

int64_t kernel_sys_timer_create(KernelTask *task, uint64_t clock, uint64_t event, uint64_t created) {
    KernelProcess *process = task->process;
    if (!may_have_timers(process)) return -LINUX_ENOSYS;
    uint32_t base;
    switch ((int32_t)clock) {
    case KERNEL_CLOCK_REALTIME:
    case CLOCK_REALTIME_ALARM_: base = KERNEL_CLOCK_REALTIME; break;
    case KERNEL_CLOCK_MONOTONIC:
    case KERNEL_CLOCK_BOOTTIME:
    case CLOCK_BOOTTIME_ALARM_: base = KERNEL_CLOCK_MONOTONIC; break;
    // Clocks Linux has no timers on.
    case KERNEL_CLOCK_MONOTONIC_RAW:
    case KERNEL_CLOCK_REALTIME_COARSE:
    case KERNEL_CLOCK_MONOTONIC_COARSE: return -LINUX_EOPNOTSUPP;
    // The CPU-time clocks (31-timers.md, 2.5) are not yet.
    default: return -LINUX_EINVAL;
    }
    GuestSigevent sigevent = {.signo = SIGALRM_, .notify = SIGEV_SIGNAL_};
    int given = event != 0;
    if (given && guest_copy_in(process->memory, event, &sigevent, sizeof(sigevent))) return -LINUX_EFAULT;
    switch (sigevent.notify) {
    case SIGEV_NONE_: break;
    case SIGEV_SIGNAL_:
    case SIGEV_THREAD_: // the C library's, done in user space; the kernel posts its signal
        if (sigevent.signo < 1 || sigevent.signo > 64) return -LINUX_EINVAL;
        sigevent.notify = SIGEV_SIGNAL_;
        break;
    case SIGEV_SIGNAL_ | SIGEV_THREAD_ID_:
        if (sigevent.signo < 1 || sigevent.signo > 64 || !thread_of(process, sigevent.tid)) return -LINUX_EINVAL;
        sigevent.notify = SIGEV_THREAD_ID_;
        break;
    default: return -LINUX_EINVAL;
    }
    // Linux's alarm_timer_create: an alarm wakes the machine, which CAP_WAKE_ALARM alone may ask.
    if (((int32_t)clock == CLOCK_REALTIME_ALARM_ || (int32_t)clock == CLOCK_BOOTTIME_ALARM_) &&
        !kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_WAKE_ALARM))
        return -LINUX_EPERM;
    KernelTimers *timers = timers_of(process);
    if (!timers) return -LINUX_ENOMEM;
    kernel_mutex_lock(&timers->lock);
    int32_t id = KERNEL_TIMERS_MAX;
    for (unsigned w = 0; w < TIMER_WORDS; ++w) {
        uint64_t free_bits = ~timers->used_mask[w];
        if (free_bits) {
            id = (int32_t)((w << 6) + (unsigned)__builtin_ctzll(free_bits));
            break;
        }
    }
    if (id == KERNEL_TIMERS_MAX) {
        kernel_mutex_unlock(&timers->lock);
        return -LINUX_EAGAIN;
    }
    timers->used_mask[(unsigned)id >> 6] |= UINT64_C(1) << ((unsigned)id & 63u);
    // Without a sigevent: SIGALRM, its si_value the timer's id.
    timers->posix[id] = (Timer){.used = 1, .notify = (uint8_t)sigevent.notify, .clock = base, .signo = sigevent.signo,
                                .tid = sigevent.tid, .value = given ? sigevent.value : (uint64_t)id,
                                .arming = timers->posix[id].arming + 1};
    kernel_mutex_unlock(&timers->lock);
    int32_t out = id;
    if (guest_copy_out(process->memory, created, &out, sizeof(out))) {
        kernel_sys_timer_delete(task, (uint64_t)id);
        return -LINUX_EFAULT;
    }
    return 0;
}

static void posix_get_locked(KernelTimers *timers, Timer *timer, int32_t id, GuestItimerspec *out) {
    *out = (GuestItimerspec){.interval = ns_timespec(timer->interval), .value = ns_timespec(remaining_locked(timers, timer, id))};
}

int64_t kernel_sys_timer_settime(KernelTask *task, uint64_t id, uint64_t flags, uint64_t value, uint64_t old) {
    KernelProcess *process = task->process;
    GuestItimerspec next;
    if (!value) return -LINUX_EINVAL;
    if (guest_copy_in(process->memory, value, &next, sizeof(next))) return -LINUX_EFAULT;
    if (next.value.sec < 0 || next.value.nsec < 0 || next.value.nsec >= NS_PER_SECOND || next.interval.sec < 0 ||
        next.interval.nsec < 0 || next.interval.nsec >= NS_PER_SECOND)
        return -LINUX_EINVAL;
    KernelTimers *timers;
    Timer *timer = posix_locked(process, id, &timers);
    if (!timer) return -LINUX_EINVAL;
    GuestItimerspec previous;
    if (old) posix_get_locked(timers, timer, (int32_t)id, &previous);
    int64_t expiry = timespec_ns(next.value), error = 0;
    // A signal of the old setting may still be pending: the new one counts afresh.
    timer->queued = 0;
    timer->overrun = 0;
    timer->expires = 0;
    timer->interval = 0;
    timer_set_armed(timers, (int32_t)id, 0);
    ++timer->arming;
    if (expiry) {
        timer->interval = timespec_ns(next.interval);
        timer->expires = flags & TIMER_ABSTIME_ ? expiry : add_saturated(clock_now(timer->clock), expiry);
        timer_set_armed(timers, (int32_t)id, 1);
        error = rearm_locked(timers);
    }
    kernel_mutex_unlock(&timers->lock);
    if (error) return error;
    return old && guest_copy_out(process->memory, old, &previous, sizeof(previous)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sys_timer_gettime(KernelTask *task, uint64_t id, uint64_t value) {
    KernelTimers *timers;
    Timer *timer = posix_locked(task->process, id, &timers);
    if (!timer) return -LINUX_EINVAL;
    GuestItimerspec current;
    posix_get_locked(timers, timer, (int32_t)id, &current);
    kernel_mutex_unlock(&timers->lock);
    return guest_copy_out(task->process->memory, value, &current, sizeof(current)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sys_timer_getoverrun(KernelTask *task, uint64_t id) {
    KernelTimers *timers;
    Timer *timer = posix_locked(task->process, id, &timers);
    if (!timer) return -LINUX_EINVAL;
    int64_t overrun = timer->last_overrun;
    kernel_mutex_unlock(&timers->lock);
    return overrun;
}

int64_t kernel_sys_timer_delete(KernelTask *task, uint64_t id) {
    KernelTimers *timers;
    Timer *timer = posix_locked(task->process, id, &timers);
    if (!timer) return -LINUX_EINVAL;
    // A signal it posted stays pending, and is dropped when taken (kernel_timer_taken), as Linux's.
    timer_set_armed(timers, (int32_t)id, 0);
    timers->used_mask[(unsigned)id >> 6] &= ~(UINT64_C(1) << ((unsigned)id & 63u));
    *timer = (Timer){.arming = timer->arming + 1};
    kernel_mutex_unlock(&timers->lock);
    return 0;
}

int kernel_timer_taken(KernelProcess *process, LinuxSignalfdSiginfo *info) {
    if (info->ssi_code != LINUX_SI_TIMER) return 1;
    uint32_t arming = info->timer_arming;
    info->timer_arming = 0;
    KernelTimers *timers;
    Timer *timer = posix_locked(process, info->ssi_tid, &timers);
    if (!timer) return 0; // deleted, or gone with an exec
    int current = timer->arming == arming;
    if (current && timer->queued) {
        // The expiries since the timer thread last looked count too, from the clock, as Linux
        // counts them when it rearms a timer whose signal is taken (common_hrtimer_rearm): what
        // the signal carries does not depend on when the timer thread got to run.
        int64_t now = timer->interval && timer->expires ? clock_now(timer->clock) : 0;
        if (now && now >= timer->expires) count_overruns(timer, forward(timer, now));
        timer->last_overrun = (uint32_t)timer->overrun;
        info->ssi_overrun = timer->last_overrun;
        timer->overrun = 0;
        timer->queued = 0;
    }
    kernel_mutex_unlock(&timers->lock);
    return current;
}

// ---- The process's life ---------------------------------------------------------------------------

// A copy the host's fork made: no thread runs it here, and the one that did may have held the lock.
static void unthreaded(KernelTimers *timers, KernelProcess *process) {
    kernel_mutex_init(&timers->lock);
    kernel_cond_init(&timers->changed);
    kernel_cond_init(&timers->ended);
    timers->thread = 0;
    timers->stopping = 0;
    timers->service = (KernelTask){.process = process};
    timers->sched = process->sched;
    timers->due = (KernelSchedTimer){0};
}

static void destroy(KernelTimers *timers) {
    kernel_cond_destroy(&timers->ended);
    kernel_cond_destroy(&timers->changed);
    kernel_mutex_destroy(&timers->lock);
    free(timers);
}

void kernel_timers_forked(KernelProcess *process) {
    KernelTimers *timers = process->timers;
    if (!timers) return;
    unthreaded(timers, process);
    timers->real = (Timer){0};
    memset(timers->used_mask, 0, sizeof(timers->used_mask));
    memset(timers->armed_mask, 0, sizeof(timers->armed_mask));
    timers->armed_realtime = 0;
    memset(timers->posix, 0, sizeof(timers->posix));
}

void kernel_timers_move(KernelProcess *to, KernelProcess *from) {
    if (to == from) return;
    kernel_timers_forget(to);
    KernelTimers *timers = from->timers;
    from->timers = NULL;
    to->timers = timers;
    if (!timers) return;
    unthreaded(timers, to);
    // What runs needs a thread of this host process.
    int running = timers->real.expires != 0;
    for (unsigned w = 0; w < TIMER_WORDS && !running; ++w) running = timers->armed_mask[w] != 0;
    if (running) {
        kernel_mutex_lock(&timers->lock);
        (void)rearm_locked(timers);
        kernel_mutex_unlock(&timers->lock);
    }
}

void kernel_timers_forget(KernelProcess *process) {
    KernelTimers *timers = process->timers;
    process->timers = NULL;
    if (!timers) return;
    unthreaded(timers, process);
    destroy(timers);
}

void kernel_timers_on_exec(KernelProcess *process) {
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (!timers) return;
    kernel_mutex_lock(&timers->lock);
    for (unsigned w = 0; w < TIMER_WORDS; ++w) {
        uint64_t bits = timers->used_mask[w];
        while (bits) {
            unsigned id = (w << 6) + (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            timers->posix[id] = (Timer){.arming = timers->posix[id].arming + 1};
        }
        timers->used_mask[w] = 0;
        timers->armed_mask[w] = 0;
    }
    timers->armed_realtime = 0;
    kernel_mutex_unlock(&timers->lock);
}

void kernel_timers_release(KernelProcess *process) {
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (!timers) return;
    // The thread ends by itself; the process's memory lasts until its host process ends, so the
    // timers stay where the thread may still look.
    kernel_mutex_lock(&timers->lock);
    timers->stopping = 1;
    timers->real.expires = 0;
    for (unsigned w = 0; w < TIMER_WORDS; ++w) {
        uint64_t bits = timers->armed_mask[w];
        while (bits) {
            unsigned id = (w << 6) + (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            timers->posix[id].expires = 0;
        }
        timers->armed_mask[w] = 0;
    }
    timers->armed_realtime = 0;
    if (timers->sched) kernel_sched_timer_cancel(timers->sched, &timers->due);
    kernel_cond_signal(&timers->changed);
    kernel_mutex_unlock(&timers->lock);
}

void kernel_timers_end(KernelProcess *process, KernelTask *waiter) {
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (!timers) return;
    kernel_timers_release(process);
    kernel_mutex_lock(&timers->lock);
    if (timers->thread) {
        // The thread may be waiting for the locks `waiter` holds, to post what expired.
        kernel_mutex_unlock(&timers->lock);
        kernel_block_begin(waiter);
        kernel_mutex_lock(&timers->lock);
        while (timers->thread) kernel_cond_wait(&timers->ended, &timers->lock);
        kernel_mutex_unlock(&timers->lock);
        kernel_block_end(waiter);
    } else {
        kernel_mutex_unlock(&timers->lock);
    }
    if (timers->sched) {
        // Another worker may be in timers_due, and wait there for the locks `waiter` holds.
        kernel_block_begin(waiter);
        kernel_sched_timer_end(timers->sched, &timers->due);
        kernel_block_end(waiter);
    }
    process->timers = NULL;
    destroy(timers);
}

void kernel_timers_export_real(KernelProcess *process, KernelItimerState *out) {
    *out = (KernelItimerState){0};
    KernelTimers *timers = __atomic_load_n(&process->timers, __ATOMIC_ACQUIRE);
    if (!timers) return;
    kernel_mutex_lock(&timers->lock);
    if (timers->real.expires) *out = (KernelItimerState){remaining_locked(timers, &timers->real, -1), timers->real.interval};
    kernel_mutex_unlock(&timers->lock);
}

void kernel_timers_import_real(KernelProcess *process, const KernelItimerState *state) {
    if (!state->value || !may_have_timers(process)) return;
    KernelTimers *timers = timers_of(process);
    if (!timers) return;
    kernel_mutex_lock(&timers->lock);
    (void)itimer_set_locked(timers, state->value, state->interval);
    kernel_mutex_unlock(&timers->lock);
}
