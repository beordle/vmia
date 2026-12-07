#ifndef ELF_RUNTIME_CORE_CLOCK_H
#define ELF_RUNTIME_CORE_CLOCK_H

// The guest's clocks (refactor/11-snapshot.md, "时钟").
//
// The guest's monotonic clocks (CLOCK_MONOTONIC, _RAW, _COARSE and CLOCK_BOOTTIME) are the host's
// monotonic clock plus an offset, so that a process restored from a snapshot, on this host or
// another, never sees them go back: the restore sets the offset to the guest time the snapshot was
// taken at minus the new host's monotonic time. CLOCK_REALTIME is the host's: wall-clock time is
// the same everywhere. The offset is zero until a restore sets it. It is the instance's: every
// process of one instance has the same offset, which fork copies and each process's snapshot
// records.
//
// Everything in core/ measures time with kernel_clock_monotonic_ns, which is the guest's clock:
// what the guest reads (clock_gettime, the vDSO's data page, emulated RDTSC, /proc/uptime), the
// deadlines it gives (timerfd, futex, clock_nanosleep with TIMER_ABSTIME) and the kernel's own
// relative timeouts. Only a host call that takes an absolute time on the host's own clock needs
// the host's time: kernel_clock_to_host converts.

#include <stdint.h>

enum {
    KERNEL_CLOCK_REALTIME = 0,
    KERNEL_CLOCK_MONOTONIC = 1,
    KERNEL_CLOCK_PROCESS_CPUTIME_ID = 2,
    KERNEL_CLOCK_THREAD_CPUTIME_ID = 3,
    KERNEL_CLOCK_MONOTONIC_RAW = 4,
    KERNEL_CLOCK_REALTIME_COARSE = 5,
    KERNEL_CLOCK_MONOTONIC_COARSE = 6,
    KERNEL_CLOCK_BOOTTIME = 7,
};

// Nanoseconds of the guest's monotonic clock, and of the realtime clock (the host's).
int64_t kernel_clock_monotonic_ns(void);
int64_t kernel_clock_realtime_ns(void);

// The host's monotonic clock and its realtime clock, in nanoseconds (each host's host_sync.c). The
// monotonic clock does not advance while the host is asleep.
int64_t host_clock_monotonic_ns(void);
int64_t host_clock_realtime_ns(void);
// The CPU time the calling host thread has used, in nanoseconds, and the page faults the host took
// for it (minor, major), as perf's software counters count them (core/perf/perf.h). A host that
// does not count faults per thread leaves them 0.
int64_t host_thread_cpu_ns(void);
void host_thread_faults(uint64_t *minor, uint64_t *major);
// The host's cheapest monotonic clock, as of its last tick (Linux CLOCK_MONOTONIC_COARSE, macOS
// CLOCK_UPTIME_RAW_APPROX, Windows' tick count): for deadlines checked often that may be late by
// a tick, such as whether the vDSO's page is due for a refresh at every system call.
int64_t host_clock_coarse_ns(void);

// The offset of the guest's monotonic clocks from the host's, and setting it (a restore does).
int64_t kernel_clock_offset_ns(void);
void kernel_clock_set_offset_ns(int64_t offset);

// Whether `clock` (a Linux clock id) is one of the guest's monotonic clocks, which carry the
// offset.
int kernel_clock_is_monotonic(uint32_t clock);

// Monotonic deadline for the next check of a target on a different clock.
int64_t kernel_clock_recheck_deadline_ns(int64_t target, int64_t now);

struct KernelTask;
int64_t kernel_nanosleep_guest(struct KernelTask *task, uint64_t request, uint64_t remainder);
typedef int (*KernelClockSample)(uint32_t clock, int resolution, int64_t value[2]);
int64_t kernel_clock_nanosleep_guest(struct KernelTask *task, const uint64_t args[4], KernelClockSample sample);

typedef struct {
    int64_t sec, usec;
} KernelTimeval;

typedef struct {
    KernelTimeval interval, value;
} KernelItimerval;

// The host's real interval timer (ITIMER_REAL) of the process: on expiry the host sends the process
// SIGALRM, as Linux does. A non-null replacement sets it (a zero value disarms it); a non-null
// previous returns what it was, its value the time left. 0 or a negative Linux errno.
typedef int (*KernelRealItimer)(const KernelItimerval *replacement, KernelItimerval *previous);
// getrusage(2)'s struct rusage, as x86-64 and aarch64 Linux lay it out: ru_utime and ru_stime, then
// its 14 counters in order (ru_maxrss in KiB, ru_ixrss, ..., ru_nivcsw).
typedef struct KernelRusage {
    KernelTimeval utime, stime;
    int64_t counters[14];
} KernelRusage;
enum { KERNEL_RUSAGE_SELF = 0, KERNEL_RUSAGE_CHILDREN = -1, KERNEL_RUSAGE_THREAD = 1 }; // Linux's `who`
// The host's resource usage (GuestHost.usage) of the calling process (KERNEL_RUSAGE_SELF), its
// calling thread (KERNEL_RUSAGE_THREAD) or its children waited for (KERNEL_RUSAGE_CHILDREN). 0 or
// a negative Linux errno.
typedef int (*KernelHostUsage)(struct KernelTask *task, int who, KernelRusage *out);
// getrusage(who, address) and times(address), with Linux's semantics, on the host's usage (NULL:
// ENOSYS). times returns the guest's monotonic clock in clock ticks (USER_HZ, 100 a second).
int64_t kernel_getrusage_guest(struct KernelTask *task, KernelHostUsage usage, int32_t who, uint64_t address);
int64_t kernel_times_guest(struct KernelTask *task, KernelHostUsage usage, uint64_t address);

// GUEST_ITIMER's args[0]: getitimer (args[1] which, args[2] the value), setitimer (args[1] which,
// args[2] the new value, args[3] the old), or alarm (args[1] the seconds), all with Linux's
// semantics; ITIMER_REAL only, on the host's timer.
enum { KERNEL_ITIMER_GET = 0, KERNEL_ITIMER_SET = 1, KERNEL_ITIMER_ALARM = 2 };
int64_t kernel_itimer_guest(struct KernelTask *task, const uint64_t args[4], KernelRealItimer real_timer);

// A time of the guest's `clock` in nanoseconds as the host's same clock tells it, for an absolute
// deadline handed to the host: monotonic clocks lose the offset, the others stay as they are.
// A counter of the guest's time: what the guest's RDTSC reads in translated code, which the
// vDSO's clock keeper (core/task/vdso.h) shows the guest's clocks with. Here, not in vdso.h, so that
// the translator (arch/x86_64/insn_policy.h) names it without the host's locks.
typedef struct {
    // The counter the guest's RDTSC reads in translated code; NULL keeps the vDSO page off.
    uint64_t (*read)(void);
    // Its rate in counts per second when exactly known, or 0 for the keeper to measure it against
    // the host's monotonic clock.
    uint64_t hz;
} GuestVdsoCounter;

static inline int64_t kernel_clock_to_host(uint32_t clock, int64_t guest_ns) {
    return kernel_clock_is_monotonic(clock) ? guest_ns - kernel_clock_offset_ns() : guest_ns;
}

#endif
