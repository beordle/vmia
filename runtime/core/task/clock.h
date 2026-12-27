#ifndef ELF_RUNTIME_CORE_CLOCK_H
#define ELF_RUNTIME_CORE_CLOCK_H

// The guest's clocks (refactor/11-snapshot.md, "时钟").
//
// The guest's monotonic clocks (CLOCK_MONOTONIC, _RAW, _COARSE and CLOCK_BOOTTIME) are the host's
// monotonic clock plus an offset, so that a process restored from a snapshot, on this host or
// another, never sees them go back: the restore sets the offset to the guest time the snapshot was
// taken at minus the new host's monotonic time. CLOCK_REALTIME is the host's: wall-clock time is
// the same everywhere. The offset is zero until a restore sets it. It is the instance's: every
// process of one instance has the same offset, which fork copies, the instance's shared memory
// gives a process that joins it (KernelClockShare, below), and each process's snapshot records.
//
// The host's own deadlines (rate limits, polls, watchdogs, the engine's pace) are on the host's
// clock (host_clock_monotonic_ns): a restore moves the guest's, and a host deadline taken on it
// before the restore and compared after would be off by as much (refactor/11-snapshot.md, "宿主一侧
// 的期限用哪个时钟").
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
    KERNEL_CLOCK_REALTIME_ALARM = 8,
    KERNEL_CLOCK_BOOTTIME_ALARM = 9,
    KERNEL_CLOCK_TAI = 11,
};

// Nanoseconds of the guest's monotonic clock, and of the realtime clock (the host's).
int64_t kernel_clock_monotonic_ns(void);
int64_t kernel_clock_realtime_ns(void);
int64_t kernel_clock_boottime_ns(void);
void kernel_clock_start(int64_t monotonic, int64_t boottime);

// The host's monotonic clock and its realtime clock, in nanoseconds (each host's host_sync.c). The
// monotonic clock does not advance while the host is asleep.
int64_t host_clock_monotonic_ns(void);
int64_t host_clock_realtime_ns(void);
// The host's reading of Linux clock `clock` (CLOCK_REALTIME to CLOCK_BOOTTIME, 0 to 7), or its
// resolution when `resolution`: seconds and nanoseconds in value. The monotonic clocks are the
// host's own, without the guest's offset (kernel_clock_offset_ns); the coarse ones as of the last
// tick, at most a millisecond behind; CLOCK_BOOTTIME goes on while the host sleeps, where the host
// has such a clock. 0, or a negative Linux errno (EINVAL for a clock it does not have).
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]);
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

// Virtualized AArch64 CNTVCT_EL0 tick offset so userland mach_absolute_time() / CNTVCT_EL0
// and Darwin kernel ticks remain monotonic and continuous across snapshot/restore without syscalls.
uint64_t kernel_clock_host_cntvct(void);
int64_t kernel_clock_cntvct_offset(void);
void kernel_clock_set_cntvct_offset(int64_t value);
uint64_t kernel_clock_cntvct(void);

// ---- The instance's wall clock --------------------------------------------------------------------
//
// The instance is the guest's kernel, so the wall clock is the instance's, as Linux's is the
// machine's: CLOCK_REALTIME (and CLOCK_REALTIME_COARSE, CLOCK_TAI, CLOCK_REALTIME_ALARM) is the
// host's wall clock plus `realtime_offset`, zero until a guest with CAP_SYS_TIME sets the time
// (clock_settime, settimeofday). The host's clock is never set. The instance's RTC (/dev/rtc0, the
// RTC's sysfs directory) keeps UTC apart from the system clock, as a machine's hardware clock does:
// the host's wall clock plus `rtc_offset`, which RTC_SET_TIME sets. The time zone settimeofday
// sets is the kernel's sys_tz, which gettimeofday gives back. Every process of the instance reads
// one KernelClockWall (the instance's shared memory, kernel_clock_attach); a snapshot records it
// (refactor/11-snapshot.md, "时钟") and a restore puts it back, so a time the guest set stays as far
// from true time on the host it moves to. `generation` counts the changes of realtime_offset: a
// process's vDSO page (core/task/vdso.h) takes the new offset at its next system call.
typedef struct {
    _Atomic int64_t realtime_offset, rtc_offset;
    _Atomic uint32_t generation;
    _Atomic int32_t tz_minuteswest, tz_dsttime;
    _Atomic uint32_t tz_set; // settimeofday has set the time zone (Linux's `firsttime` is no longer)
} KernelClockWall;

struct KernelTask;

// The wall clock this process reads: its instance's (`wall`, in the instance's shared memory), or
// one of its own (NULL: an instance of this process alone, a unit test).
void kernel_clock_attach(KernelClockWall *wall);
KernelClockWall *kernel_clock_wall(void);
// The RTC's time, and setting it (the caller checked CAP_SYS_TIME): nanoseconds since the epoch.
int64_t kernel_clock_rtc_ns(void);
void kernel_clock_set_rtc_ns(int64_t ns);
// clock_settime(clock, tp) and settimeofday(tv, tz) with Linux's semantics on the instance's wall
// clock (above): CLOCK_REALTIME alone is set, by CAP_SYS_TIME alone; absolute timers on it follow
// and timerfds that asked to be cancelled are.
int64_t kernel_clock_settime_guest(struct KernelTask *task, const uint64_t args[6]);
int64_t kernel_settimeofday_guest(struct KernelTask *task, const uint64_t args[6]);

// The instance's offset, in its shared memory (KernelInstanceShared.clock), for the processes that
// do not get it from a parent: a fork copies its parent's offset with its memory, but a process that
// joins a restored instance by itself (`vmia exec`, Darwin's exec workers, a session's other
// members) starts with none. A restore publishes the offset it sets (kernel_clock_restore); a
// process that joins the instance takes it (kernel_clock_join, from kernel_local_instance_init).
// Zeroed: nothing published, the host's clock is the instance's.
typedef struct {
    _Atomic int64_t offset;
    _Atomic uint32_t state; // 0 none, 1 being published, 2 published
    _Atomic int64_t cntvct_offset;
    _Atomic uint32_t cntvct_state; // 0 none, 1 being published, 2 published
    KernelClockWall wall;   // the instance's wall clock, time zone and RTC (below): the guest's state
} KernelClockShare;

// Takes the instance's offset when a restore has published one; otherwise keeps this process's.
void kernel_clock_join(KernelClockShare *share);
// Whether a restore has published the instance's offset.
int kernel_clock_published(KernelClockShare *share);
// A restore: the guest's monotonic clock goes on from `guest_ns`, the snapshot's time. The offset
// is published in `share` (NULL: an instance of this process alone) as the instance's. A session's
// members each restore their own snapshot's time, taken moments apart: the first to publish sets the
// offset, and each later one makes it the larger of the two (no member's clock goes back), takes it
// and so has the latest; kernel_clock_join after all of them did gives every member the same clock.
void kernel_clock_restore(KernelClockShare *share, int64_t guest_ns);
void kernel_clock_restore_cntvct(KernelClockShare *share, uint64_t saved_cntvct);

// Whether `clock` (a Linux clock id) is one of the guest's monotonic clocks, which carry the
// offset.
int kernel_clock_is_monotonic(uint32_t clock);

// Monotonic deadline for the next check of a target on a different clock.
int64_t kernel_clock_recheck_deadline_ns(int64_t target, int64_t now);

struct KernelTask;
// nanosleep(request, remainder) and clock_nanosleep(clock, flags, request, remainder) with Linux's
// semantics, on the guest's clocks: a handler ends them with EINTR (the time left at `remainder`
// for a relative sleep), a signal that runs none does not; an absolute one on CLOCK_REALTIME
// follows a change of that clock; the clocks that cannot sleep are EOPNOTSUPP. Where the call may
// park (core/event/park.h) it parks, the end of a relative one fixed when it first ran; otherwise
// the thread sleeps through HostThread.sleep_until where the host has it.
int64_t kernel_nanosleep_guest(struct KernelTask *task, uint64_t request, uint64_t remainder);
int64_t kernel_clock_nanosleep_guest(struct KernelTask *task, const uint64_t args[4]);
// clock_gettime, clock_getres, gettimeofday and time: the guest's clocks, from the host's
// (host_clock_sample) with the monotonic ones ahead by the guest's offset, and the process's own
// CPU clocks (kernel_cpu_clock), with Linux's arguments.
typedef enum { KERNEL_CLOCK_GETTIME, KERNEL_CLOCK_GETRES, KERNEL_GETTIMEOFDAY, KERNEL_TIME } KernelClockCall;
int64_t kernel_clock_call(struct KernelTask *task, KernelClockCall call, const uint64_t args[6]);

typedef struct {
    int64_t sec, usec;
} KernelTimeval;

// getrusage(2)'s struct rusage, as x86-64 and aarch64 Linux lay it out: ru_utime and ru_stime, then
// its 14 counters in order (ru_maxrss in KiB, ru_ixrss, ..., ru_nivcsw).
typedef struct KernelRusage {
    KernelTimeval utime, stime;
    int64_t counters[14];
} KernelRusage;
enum { KERNEL_RUSAGE_SELF = 0, KERNEL_RUSAGE_CHILDREN = -1, KERNEL_RUSAGE_THREAD = 1 }; // Linux's `who`
// The host's resource usage (HostTask.usage, core/host.h) of the calling process (KERNEL_RUSAGE_SELF), its
// calling thread (KERNEL_RUSAGE_THREAD) or its children waited for (KERNEL_RUSAGE_CHILDREN). 0 or
// a negative Linux errno.
typedef int (*KernelHostUsage)(struct KernelTask *task, int who, KernelRusage *out);
// Linux USER_HZ for times(), /proc CPU counters and AT_CLKTCK.
enum { KERNEL_USER_HZ = 100 };
// getrusage(who, address) and times(address), with Linux's semantics, on the host's usage (NULL:
// ENOSYS). times returns the guest's monotonic clock in clock ticks (USER_HZ, 100 a second).
// RUSAGE_SELF's and times' own CPU times are the process's (kernel_process_cpu) where the host
// counts its threads' (HostThread.cpu_time), the host's otherwise.
int64_t kernel_getrusage_guest(struct KernelTask *task, KernelHostUsage usage, int32_t who, uint64_t address);
int64_t kernel_times_guest(struct KernelTask *task, KernelHostUsage usage, uint64_t address);

// ---- A process's CPU time ------------------------------------------------------------------------
//
// Linux counts CPU time per thread, and a process's is its threads': those that ended and those
// that run. A host process may run several guest processes (refactor/22-single-process.md, section
// 15), so the host's count of its own process is not a guest process's: core sums it from the
// threads, with the host's count of each host thread (HostThread.cpu_time, a primitive). A thread
// counts from the moment it joins a process (kernel_task_link, kernel_task_alone: what the host
// thread used before, as another process's or as nothing, is not this one's) until it leaves it
// (kernel_task_unlink), when what it used goes to the process's total of ended threads. A vfork
// child's thread so counts as the child's until it is its parent's again. The process's total goes
// to the process table as it ends (kernel_process_exit), for its parent's RUSAGE_CHILDREN, wait4's
// rusage and SIGCHLD's si_utime. Without the primitive the host's own count of its process is used.

typedef struct KernelCpuTime {
    uint64_t user_ns, system_ns;
} KernelCpuTime;

struct KernelProcess;
// The spin lock (KernelProcess.cpu_lock) under which the process's thread list changes, besides
// the locks of the SIGNAL class: a sum of its threads takes it alone.
void kernel_cpu_lock(struct KernelProcess *process);
void kernel_cpu_unlock(struct KernelProcess *process);
// `task` joins its process, or leaves it, as it goes on or off its list: under kernel_cpu_lock,
// from kernel_task_link, kernel_task_alone and kernel_task_unlink.
void kernel_cpu_join(struct KernelTask *task);
void kernel_cpu_slice_begin(struct KernelTask *task, uintptr_t worker);
uint64_t kernel_cpu_slice_used(struct KernelTask *task);
uint64_t kernel_cpu_slice_end(struct KernelTask *task);
void kernel_cpu_leave(struct KernelTask *task);
// A fork child's process, which the host forked (its threads were its parent's): it has used none.
// On its only thread, before any other runs (kernel_signal_on_fork, kernel_process_forked).
void kernel_cpu_forked(struct KernelProcess *process);
// `to` goes on as `from` (an execve that makes a new process, kernel_inprocess_exec): it has used
// what `from` used so far.
void kernel_cpu_carry(struct KernelProcess *to, struct KernelProcess *from);
// The CPU time `process` has used: 0, or -ENOSYS where the host does not count its threads'.
int kernel_process_cpu(struct KernelProcess *process, KernelCpuTime *out);
// The CPU time thread `tid` of `process` has used: 0, -ENOENT, or -ENOSYS.
int kernel_process_task_cpu(struct KernelProcess *process, int32_t tid, KernelCpuTime *out);
// clock_gettime (resolution 0) and clock_getres (1) of the CPU clocks the kernel answers: the
// calling process's (CLOCK_PROCESS_CPUTIME_ID, and the clock of its own pid that
// clock_getcpuclockid makes) and its threads' by tid (pthread_getcpuclockid's). 0 with value[0]
// seconds and value[1] nanoseconds, a negative errno, or -ENOSYS for a clock the host answers.
int kernel_cpu_clock(struct KernelTask *task, uint32_t clock, int resolution, int64_t value[2]);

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
