// What every 32-bit ABI of a 64-bit process shares (core/syscall_compat.h): the dispatch through
// an ABI's table, and the converters of Linux's kernel/compat.c, fs/compat*.c and the compat_sys_*
// beside each call, whose 32-bit structures are the same in IA-32 and AArch32 (compat_timespec,
// compat_iovec, compat_msghdr, compat_siginfo, ...). Each makes the native call by name
// (COMPAT_NATIVE_CALLS), which the ABI numbers. refactor/57-ia32.md says what each converts.

#include "syscall_compat.h"
#include "syscall_aarch32.h"
#include "syscall_ia32.h"

#include "abi_wire.h"
#include "guest.h"
#include "linux_errno.h"
#include "core/event/park.h"
#include "core/task/signal.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "abi/guest_abi.h"

#include <stddef.h>
#include <string.h>

#define COMPAT_X86(name, x86, a64) [COMPAT_NR_##name] = (x86),
#define COMPAT_A64(name, x86, a64) [COMPAT_NR_##name] = (a64),
#define NONE COMPAT_NO_CALL
const uint16_t compat_native_x86_64[COMPAT_NATIVE_COUNT] = {COMPAT_NATIVE_CALLS(COMPAT_X86)};
const uint16_t compat_native_aarch64[COMPAT_NATIVE_COUNT] = {COMPAT_NATIVE_CALLS(COMPAT_A64)};
#undef NONE
#undef COMPAT_X86
#undef COMPAT_A64

// ---- The ABIs -----------------------------------------------------------------------------------

static const CompatAbi *abi_of(GuestMachine machine) {
    switch (machine) {
    case GUEST_I386: return &kernel_compat_ia32;
    case GUEST_AARCH32: return &kernel_compat_aarch32;
    default: return NULL;
    }
}

int kernel_compat_machine(GuestMachine machine) { return abi_of(machine) != NULL; }

GuestMachine kernel_compat_native_machine(GuestMachine machine) {
    const CompatAbi *abi = abi_of(machine);
    return abi ? abi->native : machine;
}

static const CompatEntry *entry_of(const CompatAbi *abi, uint64_t number, const char **name) {
    if (number >= abi->count) return abi->beyond ? abi->beyond(number, name) : NULL;
    if (!abi->table[number].native) return NULL;
    if (name) *name = abi->names[number];
    return &abi->table[number];
}

uint64_t kernel_compat_native_number(GuestMachine machine, uint64_t number) {
    const CompatAbi *abi = abi_of(machine);
    if (!abi) return number;
    const CompatEntry *entry = entry_of(abi, number, NULL);
    return entry ? (uint64_t)entry->native - 1 : UINT64_MAX;
}

const char *kernel_compat_syscall_name(GuestMachine machine, uint64_t number) {
    const CompatAbi *abi = abi_of(machine);
    const char *name = NULL;
    return abi && entry_of(abi, number, &name) ? name : NULL;
}

GuestSyscallResult kernel_compat_dispatch(const CompatAbi *abi, KernelTask *task, const GuestSyscall *call) {
    const CompatEntry *entry = entry_of(abi, call->number, NULL);
    if (!entry) return compat_value(-LINUX_ENOSYS);
    CompatCall c = {.task = task, .call = call, .memory = task->process->memory, .abi = abi};
    for (int i = 0; i < 6; ++i)
        c.a[i] = entry->sign >> i & 1 ? compat_sx(call->args[i]) : (uint32_t)call->args[i];
    task->compat_call = 1;
    GuestSyscallResult result = entry->convert ? entry->convert(&c)
                                               : compat_native(&c, entry->native - 1u, c.a[0], c.a[1], c.a[2], c.a[3],
                                                               c.a[4], c.a[5]);
    task->compat_call = 0;
    return result;
}

// ---- One call -----------------------------------------------------------------------------------

static GuestSyscallResult value(int64_t v) { return compat_value(v); }
static int failed(GuestSyscallResult r) { return compat_failed(r); }
static uint64_t sx(uint64_t v) { return compat_sx(v); }

GuestSyscallResult compat_native(CompatCall *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                 uint64_t a4, uint64_t a5) {
    GuestSyscall call = {.number = number, .args = {a0, a1, a2, a3, a4, a5}, .regs = c->call->regs,
                         .seccomp_checked = c->call->seccomp_checked};
    return c->abi->dispatch(c->task, &call);
}

int compat_has(const CompatCall *c, CompatNative which) { return c->abi->numbers[which] != COMPAT_NO_CALL; }

GuestSyscallResult compat_sys(CompatCall *c, CompatNative which, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
    if (!compat_has(c, which)) return value(-LINUX_ENOSYS);
    return compat_native(c, c->abi->numbers[which], a0, a1, a2, a3, a4, a5);
}

uint64_t compat_scratch(CompatCall *c, size_t size) {
    enum { MARGIN = 256, MOST = 64 << 10 };
    if (!c->scratch) {
        if (!c->call->regs || !c->task->process->abi) return 0;
        c->scratch = (c->task->process->abi->stack_pointer(c->call->regs) - MARGIN) & ~(uint64_t)15;
    }
    if (size > MOST || c->scratch < size + 4096) return 0;
    c->scratch = (c->scratch - size) & ~(uint64_t)15;
    return c->scratch;
}

int compat_in(CompatCall *c, uint64_t address, void *out, size_t size) {
    return guest_copy_in(c->memory, address, out, size) ? -LINUX_EFAULT : 0;
}

int compat_out(CompatCall *c, uint64_t address, const void *bytes, size_t size) {
    return guest_copy_out(c->memory, address, bytes, size) ? -LINUX_EFAULT : 0;
}

uint64_t compat_put(CompatCall *c, const void *bytes, size_t size) {
    uint64_t at = compat_scratch(c, size);
    return at && !compat_out(c, at, bytes, size) ? at : 0;
}

uint64_t compat_arg64(CompatCall *c, int *slot) {
    if (c->abi->pair_aligned) *slot = (*slot + 1) & ~1;
    if (*slot > 4) return 0;
    uint64_t v = compat_join(c->a[*slot], c->a[*slot + 1]);
    *slot += 2;
    return v;
}

#define scratch compat_scratch
#define in compat_in
#define out compat_out
#define put compat_put
#define sys compat_sys

// ---- Time --------------------------------------------------------------------------------------

typedef struct { int32_t sec, nsec; } Timespec32;
typedef struct { int32_t sec, usec; } Timeval32;
typedef struct { int64_t sec, nsec; } Timespec64;
typedef struct { int64_t sec, usec; } Timeval64;

int compat_timespec_in(CompatCall *c, uint64_t from, uint64_t *to) {
    *to = 0;
    if (!from) return 0;
    Timespec32 t;
    if (in(c, from, &t, sizeof(t))) return -LINUX_EFAULT;
    Timespec64 wide = {t.sec, t.nsec};
    return (*to = put(c, &wide, sizeof(wide))) ? 0 : -LINUX_EFAULT;
}

int compat_timespec_out(CompatCall *c, uint64_t wide_at, uint64_t to) {
    Timespec64 wide;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    Timespec32 t = {(int32_t)wide.sec, (int32_t)wide.nsec};
    return out(c, to, &t, sizeof(t));
}

int compat_timeval_in(CompatCall *c, uint64_t from, uint64_t *to, size_t count) {
    *to = 0;
    if (!from) return 0;
    Timeval64 wide[2];
    for (size_t i = 0; i < count; ++i) {
        Timeval32 t;
        if (in(c, from + i * sizeof(t), &t, sizeof(t))) return -LINUX_EFAULT;
        wide[i] = (Timeval64){t.sec, t.usec};
    }
    return (*to = put(c, wide, count * sizeof(wide[0]))) ? 0 : -LINUX_EFAULT;
}

int compat_timeval_out(CompatCall *c, uint64_t wide_at, uint64_t to, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        Timeval64 wide;
        if (in(c, wide_at + i * sizeof(wide), &wide, sizeof(wide))) return -LINUX_EFAULT;
        Timeval32 t = {(int32_t)wide.sec, (int32_t)wide.usec};
        if (out(c, to + i * sizeof(t), &t, sizeof(t))) return -LINUX_EFAULT;
    }
    return 0;
}

#define timespec_in compat_timespec_in
#define timespec_out compat_timespec_out
#define timeval_in compat_timeval_in
#define timeval_out compat_timeval_out

// A call whose argument `slot` is a struct timespec, in (`dir` & 1) and out (`dir` & 2).
static GuestSyscallResult with_timespec(CompatCall *c, CompatNative which, int slot, int dir, size_t count) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    uint64_t user = c->a[slot];
    if (user) {
        uint64_t wide = scratch(c, count * sizeof(Timespec64));
        if (!wide) return value(-LINUX_EFAULT);
        for (size_t i = 0; (dir & 1) && i < count; ++i) {
            Timespec32 t;
            if (in(c, user + i * sizeof(t), &t, sizeof(t))) return value(-LINUX_EFAULT);
            Timespec64 w = {t.sec, t.nsec};
            if (out(c, wide + i * sizeof(w), &w, sizeof(w))) return value(-LINUX_EFAULT);
        }
        args[slot] = wide;
    }
    GuestSyscallResult r = sys(c, which, args[0], args[1], args[2], args[3], args[4], args[5]);
    // clock_nanosleep and nanosleep write what remains when interrupted.
    int wrote = !failed(r) || r.value == -LINUX_EINTR;
    for (size_t i = 0; user && (dir & 2) && wrote && i < count; ++i)
        if (timespec_out(c, args[slot] + i * sizeof(Timespec64), user + i * sizeof(Timespec32))) return value(-LINUX_EFAULT);
    return r;
}

// itimerspec (timer_settime, timerfd_settime: new in `in_slot`, old out in `out_slot`; gettime: out).
static GuestSyscallResult with_itimerspec(CompatCall *c, CompatNative which, int in_slot, int out_slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    if (in_slot >= 0 && c->a[in_slot]) {
        Timespec32 t[2];
        if (in(c, c->a[in_slot], t, sizeof(t))) return value(-LINUX_EFAULT);
        Timespec64 w[2] = {{t[0].sec, t[0].nsec}, {t[1].sec, t[1].nsec}};
        if (!(args[in_slot] = put(c, w, sizeof(w)))) return value(-LINUX_EFAULT);
    }
    if (out_slot >= 0 && c->a[out_slot] && !(args[out_slot] = scratch(c, 2 * sizeof(Timespec64))))
        return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, which, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (!failed(r) && out_slot >= 0 && c->a[out_slot])
        for (int i = 0; i < 2; ++i)
            if (timespec_out(c, args[out_slot] + i * sizeof(Timespec64), c->a[out_slot] + i * sizeof(Timespec32)))
                return value(-LINUX_EFAULT);
    return r;
}

// itimerval (setitimer, getitimer).
static GuestSyscallResult with_itimerval(CompatCall *c, CompatNative which, int in_slot, int out_slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    if (in_slot >= 0 && c->a[in_slot] && timeval_in(c, c->a[in_slot], &args[in_slot], 2)) return value(-LINUX_EFAULT);
    if (c->a[out_slot] && !(args[out_slot] = scratch(c, 2 * sizeof(Timeval64)))) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, which, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (!failed(r) && c->a[out_slot] && timeval_out(c, args[out_slot], c->a[out_slot], 2)) return value(-LINUX_EFAULT);
    return r;
}

// gettimeofday, settimeofday: a struct timeval, and a struct timezone as it is.
static GuestSyscallResult timeofday(CompatCall *c, int set) {
    uint64_t tv = 0;
    if (c->a[0]) {
        if (set ? timeval_in(c, c->a[0], &tv, 1) : !(tv = scratch(c, sizeof(Timeval64)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = sys(c, set ? COMPAT_NR_SETTIMEOFDAY : COMPAT_NR_GETTIMEOFDAY, tv, c->a[1], 0, 0, 0, 0);
    if (failed(r) || set || !c->a[0]) return r;
    return timeval_out(c, tv, c->a[0], 1) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_gettimeofday(CompatCall *c) { return timeofday(c, 0); }
GuestSyscallResult compat_sys_settimeofday(CompatCall *c) { return timeofday(c, 1); }

GuestSyscallResult compat_sys_nanosleep(CompatCall *c) { // nanosleep(request, remain)
    uint64_t request, remain = c->a[1] ? scratch(c, sizeof(Timespec64)) : 0;
    if (timespec_in(c, c->a[0], &request) || (c->a[1] && !remain)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_NANOSLEEP, request, remain, 0, 0, 0, 0);
    if (remain && r.value == -LINUX_EINTR && timespec_out(c, remain, c->a[1])) return value(-LINUX_EFAULT);
    return r;
}

GuestSyscallResult compat_sys_clock_nanosleep(CompatCall *c) { // clock_nanosleep(clock, flags, request, remain)
    uint64_t request, remain = c->a[3] ? scratch(c, sizeof(Timespec64)) : 0;
    if (timespec_in(c, c->a[2], &request) || (c->a[3] && !remain)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_CLOCK_NANOSLEEP, c->a[0], c->a[1], request, remain, 0, 0);
    if (remain && r.value == -LINUX_EINTR && timespec_out(c, remain, c->a[3])) return value(-LINUX_EFAULT);
    return r;
}

GuestSyscallResult compat_sys_clock_settime(CompatCall *c) { return with_timespec(c, COMPAT_NR_CLOCK_SETTIME, 1, 1, 1); }
GuestSyscallResult compat_sys_clock_gettime(CompatCall *c) { return with_timespec(c, COMPAT_NR_CLOCK_GETTIME, 1, 2, 1); }
GuestSyscallResult compat_sys_clock_getres(CompatCall *c) { return with_timespec(c, COMPAT_NR_CLOCK_GETRES, 1, 2, 1); }

GuestSyscallResult compat_sys_sched_rr_get_interval(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_timespec(c, COMPAT_NR_SCHED_RR_GET_INTERVAL, 1, 2, 1);
}

GuestSyscallResult compat_sys_setitimer(CompatCall *c) { return with_itimerval(c, COMPAT_NR_SETITIMER, 1, 2); }
GuestSyscallResult compat_sys_getitimer(CompatCall *c) { return with_itimerval(c, COMPAT_NR_GETITIMER, -1, 1); }

// The sigevent of timer_create: sigev_value is 32 bits wide, the union's pointers too.
GuestSyscallResult compat_sys_timer_create(CompatCall *c) {
    uint64_t event = 0;
    if (c->a[1]) {
        unsigned char narrow[64], wide[64] = {0};
        if (in(c, c->a[1], narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        uint32_t sigval, function, attribute;
        memcpy(&sigval, narrow, 4);
        uint64_t wide_value = sigval;
        memcpy(wide, &wide_value, 8);
        memcpy(wide + 8, narrow + 4, 8); // signo, notify
        memcpy(&function, narrow + 12, 4); // the thread id, or the function
        memcpy(&attribute, narrow + 16, 4);
        uint64_t fn = function, attr = attribute;
        memcpy(wide + 16, &fn, 8);
        memcpy(wide + 24, &attr, 8);
        if (!(event = put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    return sys(c, COMPAT_NR_TIMER_CREATE, c->a[0], event, c->a[2], 0, 0, 0);
}

GuestSyscallResult compat_sys_timer_settime(CompatCall *c) { return with_itimerspec(c, COMPAT_NR_TIMER_SETTIME, 2, 3); }
GuestSyscallResult compat_sys_timer_gettime(CompatCall *c) { return with_itimerspec(c, COMPAT_NR_TIMER_GETTIME, -1, 1); }

GuestSyscallResult compat_sys_timerfd_settime(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_itimerspec(c, COMPAT_NR_TIMERFD_SETTIME, 2, 3);
}

GuestSyscallResult compat_sys_timerfd_gettime(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_itimerspec(c, COMPAT_NR_TIMERFD_GETTIME, -1, 1);
}

GuestSyscallResult compat_sys_times(CompatCall *c) {
    uint64_t wide = c->a[0] ? scratch(c, 32) : 0;
    if (c->a[0] && !wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_TIMES, wide, 0, 0, 0, 0, 0);
    if (r.exited || r.value == -LINUX_EFAULT || !wide) return r;
    int64_t t[4];
    if (in(c, wide, t, sizeof(t))) return value(-LINUX_EFAULT);
    int32_t n[4] = {(int32_t)t[0], (int32_t)t[1], (int32_t)t[2], (int32_t)t[3]};
    return out(c, c->a[0], n, sizeof(n)) ? value(-LINUX_EFAULT) : value((int32_t)r.value);
}

// utimes and futimesat on a machine without them: the times as a struct timespec[2] to utimensat,
// checked as Linux's do_compat_futimesat checks them.
static GuestSyscallResult times_through_utimensat(CompatCall *c, uint64_t dirfd, uint64_t path, uint64_t times_at) {
    uint64_t times = 0;
    if (times_at) {
        Timeval32 t[2];
        if (in(c, times_at, t, sizeof(t))) return value(-LINUX_EFAULT);
        for (int i = 0; i < 2; ++i)
            if (t[i].usec < 0 || t[i].usec >= 1000000) return value(-LINUX_EINVAL);
        Timespec64 w[2] = {{t[0].sec, (int64_t)t[0].usec * 1000}, {t[1].sec, (int64_t)t[1].usec * 1000}};
        if (!(times = put(c, w, sizeof(w)))) return value(-LINUX_EFAULT);
    }
    return sys(c, COMPAT_NR_UTIMENSAT, dirfd, path, times, 0, 0, 0);
}

GuestSyscallResult compat_sys_utimes(CompatCall *c) { // utimes(path, struct timeval[2])
    if (!compat_has(c, COMPAT_NR_UTIMES)) {
        if (!c->a[0]) return value(-LINUX_EFAULT);
        return times_through_utimensat(c, (uint64_t)(int64_t)KERNEL_AT_FDCWD, c->a[0], c->a[1]);
    }
    uint64_t times;
    if (timeval_in(c, c->a[1], &times, 2)) return value(-LINUX_EFAULT);
    return sys(c, COMPAT_NR_UTIMES, c->a[0], times, 0, 0, 0, 0);
}

GuestSyscallResult compat_sys_futimesat(CompatCall *c) { // futimesat(dirfd, path, struct timeval[2])
    if (!compat_has(c, COMPAT_NR_FUTIMESAT)) return times_through_utimensat(c, sx(c->a[0]), c->a[1], c->a[2]);
    uint64_t times;
    if (timeval_in(c, c->a[2], &times, 2)) return value(-LINUX_EFAULT);
    return sys(c, COMPAT_NR_FUTIMESAT, sx(c->a[0]), c->a[1], times, 0, 0, 0);
}

GuestSyscallResult compat_sys_utimensat(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_timespec(c, COMPAT_NR_UTIMENSAT, 2, 1, 2);
}

// ---- Futexes ------------------------------------------------------------------------------------

static GuestSyscallResult futex(CompatCall *c, int time64) {
    enum { WAIT = 0, LOCK_PI = 6, WAIT_BITSET = 9, WAIT_REQUEUE_PI = 11, LOCK_PI2 = 13 };
    unsigned op = (unsigned)c->a[1] & 127;
    int timed = op == WAIT || op == LOCK_PI || op == WAIT_BITSET || op == WAIT_REQUEUE_PI || op == LOCK_PI2;
    uint64_t timeout = c->a[3];
    if (timed && timeout && !time64 && timespec_in(c, c->a[3], &timeout)) return value(-LINUX_EFAULT);
    return sys(c, COMPAT_NR_FUTEX, c->a[0], c->a[1], c->a[2], timeout, c->a[4], c->a[5]);
}

GuestSyscallResult compat_sys_futex(CompatCall *c) { return futex(c, 0); }
GuestSyscallResult compat_sys_futex_time64(CompatCall *c) { return futex(c, 1); }

// ---- Files --------------------------------------------------------------------------------------

// The 32-bit struct stat (Linux's struct compat_stat, the same in IA-32's and ARM's
// arch/*/include/uapi/asm/stat.h: 32-bit device numbers, 16-bit mode, nlink and ids).
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink, uid, gid;
    uint32_t rdev, size, blksize, blocks, atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec, unused[2];
} Stat32;
_Static_assert(sizeof(Stat32) == 64, "struct compat_stat");

// The native struct stat at `at` (x86-64's 144 bytes, or AArch64's, asm-generic's, 128).
static int native_stat_in(CompatCall *c, uint64_t at, CompatStat *s) {
    if (c->abi->native == GUEST_X86_64) {
        LinuxStatX86_64 w;
        if (in(c, at, &w, sizeof(w))) return -LINUX_EFAULT;
        *s = (CompatStat){.dev = w.st_dev, .ino = w.st_ino, .nlink = w.st_nlink, .rdev = w.st_rdev, .mode = w.st_mode,
                          .uid = w.st_uid, .gid = w.st_gid, .size = w.st_size, .blksize = w.st_blksize,
                          .blocks = w.st_blocks, .atime = w.st_atime_sec, .atime_nsec = w.st_atime_nsec,
                          .mtime = w.st_mtime_sec, .mtime_nsec = w.st_mtime_nsec, .ctime = w.st_ctime_sec,
                          .ctime_nsec = w.st_ctime_nsec};
        return 0;
    }
    LinuxStatAArch64 w;
    if (in(c, at, &w, sizeof(w))) return -LINUX_EFAULT;
    *s = (CompatStat){.dev = w.st_dev, .ino = w.st_ino, .nlink = w.st_nlink, .rdev = w.st_rdev, .mode = w.st_mode,
                      .uid = w.st_uid, .gid = w.st_gid, .size = w.st_size, .blksize = w.st_blksize,
                      .blocks = w.st_blocks, .atime = w.st_atime_sec, .atime_nsec = w.st_atime_nsec,
                      .mtime = w.st_mtime_sec, .mtime_nsec = w.st_mtime_nsec, .ctime = w.st_ctime_sec,
                      .ctime_nsec = w.st_ctime_nsec};
    return 0;
}

enum { STAT_PATH, STAT_LPATH, STAT_FD, STAT_AT };

// The stat call `how` into scratch, its result in *s: stat, lstat and fstat where the native
// machine has them, newfstatat (AT_FDCWD) where it does not (AArch64), as Linux's own are.
static GuestSyscallResult stat_native(CompatCall *c, int how, uint64_t dirfd, uint64_t path, uint64_t flags,
                                      CompatStat *s) {
    enum { AT_SYMLINK_NOFOLLOW = 0x100 };
    size_t size = c->abi->native == GUEST_X86_64 ? sizeof(LinuxStatX86_64) : sizeof(LinuxStatAArch64);
    uint64_t buffer = scratch(c, size);
    if (!buffer) return value(-LINUX_EFAULT);
    const uint64_t cwd = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
    GuestSyscallResult r;
    if (how == STAT_FD) r = sys(c, COMPAT_NR_FSTAT, sx(dirfd), buffer, 0, 0, 0, 0);
    else if (how == STAT_AT) r = sys(c, COMPAT_NR_NEWFSTATAT, sx(dirfd), path, buffer, flags, 0, 0);
    else if (compat_has(c, how == STAT_PATH ? COMPAT_NR_STAT : COMPAT_NR_LSTAT))
        r = sys(c, how == STAT_PATH ? COMPAT_NR_STAT : COMPAT_NR_LSTAT, path, buffer, 0, 0, 0, 0);
    else r = sys(c, COMPAT_NR_NEWFSTATAT, cwd, path, buffer, how == STAT_LPATH ? AT_SYMLINK_NOFOLLOW : 0, 0, 0);
    if (failed(r)) return r;
    return native_stat_in(c, buffer, s) ? value(-LINUX_EFAULT) : r;
}

// stat, lstat, fstat: Linux's cp_compat_stat, old device numbers (8-bit major and minor) and 32-bit fields.
static GuestSyscallResult old_stat(CompatCall *c, int how, uint64_t user) {
    CompatStat s;
    GuestSyscallResult r = stat_native(c, how, c->a[0], c->a[0], 0, &s);
    if (failed(r)) return r;
    uint64_t major = (s.dev >> 8) & 0xfff, minor = (s.dev & 0xff) | ((s.dev >> 12) & 0xfff00);
    uint64_t rmajor = (s.rdev >> 8) & 0xfff, rminor = (s.rdev & 0xff) | ((s.rdev >> 12) & 0xfff00);
    if (major > 255 || minor > 255 || rmajor > 255 || rminor > 255 || s.ino >> 32 || s.size >> 31 || s.nlink > 0xffff)
        return value(-LINUX_EOVERFLOW);
    Stat32 t = {.dev = (uint32_t)(major << 8 | minor), .ino = (uint32_t)s.ino, .mode = (uint16_t)s.mode,
                .nlink = (uint16_t)s.nlink, .uid = s.uid > 0xffff ? 65534 : (uint16_t)s.uid,
                .gid = s.gid > 0xffff ? 65534 : (uint16_t)s.gid, .rdev = (uint32_t)(rmajor << 8 | rminor),
                .size = (uint32_t)s.size, .blksize = (uint32_t)s.blksize, .blocks = (uint32_t)s.blocks,
                .atime = (uint32_t)s.atime, .atime_nsec = (uint32_t)s.atime_nsec, .mtime = (uint32_t)s.mtime,
                .mtime_nsec = (uint32_t)s.mtime_nsec, .ctime = (uint32_t)s.ctime, .ctime_nsec = (uint32_t)s.ctime_nsec};
    return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
}

// stat64 and its kin: the ABI's struct stat64 (CompatAbi.stat64_encode).
static GuestSyscallResult stat64(CompatCall *c, int how, uint64_t dirfd, uint64_t path, uint64_t flags, uint64_t user) {
    CompatStat s;
    GuestSyscallResult r = stat_native(c, how, dirfd, path, flags, &s);
    if (failed(r)) return r;
    unsigned char bytes[128];
    size_t size = c->abi->stat64_encode(&s, bytes);
    return out(c, user, bytes, size) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_newstat(CompatCall *c) { return old_stat(c, STAT_PATH, c->a[1]); }
GuestSyscallResult compat_sys_newlstat(CompatCall *c) { return old_stat(c, STAT_LPATH, c->a[1]); }
GuestSyscallResult compat_sys_newfstat(CompatCall *c) { return old_stat(c, STAT_FD, c->a[1]); }
GuestSyscallResult compat_sys_stat64(CompatCall *c) { return stat64(c, STAT_PATH, 0, c->a[0], 0, c->a[1]); }
GuestSyscallResult compat_sys_lstat64(CompatCall *c) { return stat64(c, STAT_LPATH, 0, c->a[0], 0, c->a[1]); }
GuestSyscallResult compat_sys_fstat64(CompatCall *c) { return stat64(c, STAT_FD, c->a[0], 0, 0, c->a[1]); }
GuestSyscallResult compat_sys_fstatat64(CompatCall *c) { return stat64(c, STAT_AT, c->a[0], c->a[1], c->a[3], c->a[2]); }

// struct statfs64 (asm-generic's with ARCH_PACK_STATFS64, packed to 4 on IA-32 and ARM's EABI alike)
// and the 32-bit struct statfs.
typedef struct __attribute__((packed)) {
    uint32_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
} Statfs64;
_Static_assert(sizeof(Statfs64) == 84, "struct compat_statfs64");

typedef struct {
    uint32_t type, bsize, blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
} Statfs32;
_Static_assert(sizeof(Statfs32) == 64, "struct compat_statfs");

// statfs, fstatfs (`old`: the 32-bit struct statfs) and statfs64, fstatfs64 (whose size argument must
// be the structure's).
static GuestSyscallResult with_statfs(CompatCall *c, CompatNative which, int old) {
    uint64_t user = old ? c->a[1] : c->a[2];
    if (!old && c->a[1] != sizeof(Statfs64)) return value(-LINUX_EINVAL);
    uint64_t wide = scratch(c, sizeof(LinuxStatfs));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, which, c->a[0], wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    LinuxStatfs s;
    if (in(c, wide, &s, sizeof(s))) return value(-LINUX_EFAULT);
    if (!old) {
        Statfs64 t = {.type = (uint32_t)s.f_type, .bsize = (uint32_t)s.f_bsize, .blocks = s.f_blocks, .bfree = s.f_bfree,
                      .bavail = s.f_bavail, .files = s.f_files, .ffree = s.f_ffree, .fsid = {s.f_fsid[0], s.f_fsid[1]},
                      .namelen = (uint32_t)s.f_namelen, .frsize = (uint32_t)s.f_frsize, .flags = (uint32_t)s.f_flags};
        return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
    }
    // Linux's put_compat_statfs: counts that do not fit are EOVERFLOW (files and ffree of ~0 are -1).
    if ((s.f_blocks | s.f_bfree | s.f_bavail | (uint64_t)s.f_bsize | (uint64_t)s.f_frsize) >> 32 ||
        (s.f_files != UINT64_MAX && s.f_files >> 32) || (s.f_ffree != UINT64_MAX && s.f_ffree >> 32))
        return value(-LINUX_EOVERFLOW);
    Statfs32 t = {.type = (uint32_t)s.f_type, .bsize = (uint32_t)s.f_bsize, .blocks = (uint32_t)s.f_blocks,
                  .bfree = (uint32_t)s.f_bfree, .bavail = (uint32_t)s.f_bavail, .files = (uint32_t)s.f_files,
                  .ffree = (uint32_t)s.f_ffree, .fsid = {s.f_fsid[0], s.f_fsid[1]}, .namelen = (uint32_t)s.f_namelen,
                  .frsize = (uint32_t)s.f_frsize, .flags = (uint32_t)s.f_flags};
    return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_statfs(CompatCall *c) { return with_statfs(c, COMPAT_NR_STATFS, 1); }
GuestSyscallResult compat_sys_statfs64(CompatCall *c) { return with_statfs(c, COMPAT_NR_STATFS, 0); }
GuestSyscallResult compat_sys_fstatfs(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_statfs(c, COMPAT_NR_FSTATFS, 1);
}
GuestSyscallResult compat_sys_fstatfs64(CompatCall *c) {
    c->a[0] = sx(c->a[0]);
    return with_statfs(c, COMPAT_NR_FSTATFS, 0);
}

// lseek: a signed 32-bit offset. A position that does not fit in the result is cut to it, as a
// 64-bit kernel's: Linux's ksys_lseek checks it against its own 64-bit off_t.
GuestSyscallResult compat_sys_lseek(CompatCall *c) {
    return sys(c, COMPAT_NR_LSEEK, sx(c->a[0]), sx(c->a[1]), c->a[2], 0, 0, 0);
}

GuestSyscallResult compat_sys_llseek(CompatCall *c) { // _llseek(fd, high, low, result, whence)
    GuestSyscallResult r = sys(c, COMPAT_NR_LSEEK, sx(c->a[0]), compat_join(c->a[2], c->a[1]), c->a[4], 0, 0, 0);
    if (failed(r)) return r;
    int64_t position = r.value;
    return out(c, c->a[3], &position, sizeof(position)) ? value(-LINUX_EFAULT) : value(0);
}

typedef struct { uint32_t base, len; } Iovec32;
typedef struct { uint64_t base, len; } Iovec64;
enum { COMPAT_IOV_MAX = 1024 };

int compat_iovec_in(CompatCall *c, uint64_t from, uint64_t count, uint64_t *to) {
    *to = 0;
    if (count > COMPAT_IOV_MAX) return -LINUX_EINVAL;
    if (!count) return 0;
    uint64_t at = scratch(c, count * sizeof(Iovec64));
    if (!at) return -LINUX_EFAULT;
    for (uint64_t i = 0; i < count; ++i) {
        Iovec32 v;
        if (in(c, from + i * sizeof(v), &v, sizeof(v))) return -LINUX_EFAULT;
        Iovec64 w = {v.base, v.len};
        if (out(c, at + i * sizeof(w), &w, sizeof(w))) return -LINUX_EFAULT;
    }
    *to = at;
    return 0;
}

// A call whose argument `slot` is an iovec array of `count_slot` elements.
static GuestSyscallResult with_iovec(CompatCall *c, CompatNative which, int slot, int count_slot,
                                     const uint64_t in_args[6]) {
    uint64_t args[6];
    memcpy(args, in_args, sizeof(args));
    int error = compat_iovec_in(c, c->a[slot], c->a[count_slot], &args[slot]);
    if (error) return value(error);
    return sys(c, which, args[0], args[1], args[2], args[3], args[4], args[5]);
}

GuestSyscallResult compat_sys_readv(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_READV, 1, 2, (const uint64_t[6]){sx(c->a[0]), 0, c->a[2]});
}
GuestSyscallResult compat_sys_writev(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_WRITEV, 1, 2, (const uint64_t[6]){sx(c->a[0]), 0, c->a[2]});
}
// preadv and its kin take the position as two 32-bit words, wherever they lie (no pair).
GuestSyscallResult compat_sys_preadv(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_PREADV, 1, 2,
                      (const uint64_t[6]){sx(c->a[0]), 0, c->a[2], compat_join(c->a[3], c->a[4]), 0});
}
GuestSyscallResult compat_sys_pwritev(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_PWRITEV, 1, 2,
                      (const uint64_t[6]){sx(c->a[0]), 0, c->a[2], compat_join(c->a[3], c->a[4]), 0});
}
GuestSyscallResult compat_sys_preadv2(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_PREADV2, 1, 2,
                      (const uint64_t[6]){sx(c->a[0]), 0, c->a[2], compat_join(c->a[3], c->a[4]), 0, c->a[5]});
}
GuestSyscallResult compat_sys_pwritev2(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_PWRITEV2, 1, 2,
                      (const uint64_t[6]){sx(c->a[0]), 0, c->a[2], compat_join(c->a[3], c->a[4]), 0, c->a[5]});
}
GuestSyscallResult compat_sys_vmsplice(CompatCall *c) {
    return with_iovec(c, COMPAT_NR_VMSPLICE, 1, 2, (const uint64_t[6]){sx(c->a[0]), 0, c->a[2], c->a[3]});
}

// process_vm_readv, process_vm_writev: two iovec arrays.
static GuestSyscallResult process_vm(CompatCall *c, CompatNative which) {
    uint64_t local, remote;
    int error = compat_iovec_in(c, c->a[1], c->a[2], &local);
    if (!error) error = compat_iovec_in(c, c->a[3], c->a[4], &remote);
    if (error) return value(error);
    return sys(c, which, sx(c->a[0]), local, c->a[2], remote, c->a[4], c->a[5]);
}

GuestSyscallResult compat_sys_process_vm_readv(CompatCall *c) { return process_vm(c, COMPAT_NR_PROCESS_VM_READV); }
GuestSyscallResult compat_sys_process_vm_writev(CompatCall *c) { return process_vm(c, COMPAT_NR_PROCESS_VM_WRITEV); }

GuestSyscallResult compat_sys_sendfile(CompatCall *c) { // sendfile(out, in, off_t *offset, count): a 32-bit offset
    uint64_t offset = 0;
    if (c->a[2]) {
        int32_t narrow;
        if (in(c, c->a[2], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        int64_t wide = narrow;
        if (!(offset = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = sys(c, COMPAT_NR_SENDFILE, sx(c->a[0]), sx(c->a[1]), offset, c->a[3], 0, 0);
    if (!offset || r.exited) return r;
    int64_t wide;
    if (in(c, offset, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
    int32_t narrow = (int32_t)wide;
    return out(c, c->a[2], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
}

// The calls with a 64-bit argument (compat_arg64: IA-32's next two words, ARM's next even pair).
static GuestSyscallResult pread_pwrite(CompatCall *c, CompatNative which) { // (fd, buf, count, pos)
    int slot = 3;
    uint64_t position = compat_arg64(c, &slot);
    return sys(c, which, sx(c->a[0]), c->a[1], c->a[2], position, 0, 0);
}

GuestSyscallResult compat_sys_pread64(CompatCall *c) { return pread_pwrite(c, COMPAT_NR_PREAD64); }
GuestSyscallResult compat_sys_pwrite64(CompatCall *c) { return pread_pwrite(c, COMPAT_NR_PWRITE64); }
GuestSyscallResult compat_sys_truncate(CompatCall *c) { return sys(c, COMPAT_NR_TRUNCATE, c->a[0], sx(c->a[1]), 0, 0, 0, 0); }
GuestSyscallResult compat_sys_ftruncate(CompatCall *c) {
    return sys(c, COMPAT_NR_FTRUNCATE, sx(c->a[0]), sx(c->a[1]), 0, 0, 0, 0);
}
GuestSyscallResult compat_sys_truncate64(CompatCall *c) { // (path, length)
    int slot = 1;
    uint64_t length = compat_arg64(c, &slot);
    return sys(c, COMPAT_NR_TRUNCATE, c->a[0], length, 0, 0, 0, 0);
}
GuestSyscallResult compat_sys_ftruncate64(CompatCall *c) { // (fd, length)
    int slot = 1;
    uint64_t length = compat_arg64(c, &slot);
    return sys(c, COMPAT_NR_FTRUNCATE, sx(c->a[0]), length, 0, 0, 0, 0);
}
GuestSyscallResult compat_sys_readahead(CompatCall *c) { // (fd, offset, count)
    int slot = 1;
    uint64_t offset = compat_arg64(c, &slot);
    return sys(c, COMPAT_NR_READAHEAD, sx(c->a[0]), offset, slot < 6 ? c->a[slot] : 0, 0, 0, 0);
}
GuestSyscallResult compat_sys_fallocate(CompatCall *c) { // (fd, mode, offset, length)
    int slot = 2;
    uint64_t offset = compat_arg64(c, &slot);
    uint64_t length = compat_arg64(c, &slot);
    return sys(c, COMPAT_NR_FALLOCATE, sx(c->a[0]), sx(c->a[1]), offset, length, 0, 0);
}

// mmap2: the offset in units of 4096 bytes, whatever the page size (Linux's sys_mmap_pgoff on IA-32;
// arm64's aarch32_mmap2, which also wants it a whole number of its pages, as mmap does).
GuestSyscallResult compat_sys_mmap2(CompatCall *c) {
    return sys(c, COMPAT_NR_MMAP, c->a[0], c->a[1], c->a[2], c->a[3], sx(c->a[4]), c->a[5] << 12);
}

// fcntl's locks: struct flock (32-bit offsets) and the ABI's struct flock64 (IA-32's packed one, or
// ARM's EABI one, which is the native layout: CompatAbi.flock64_packed), as the native one.
typedef struct { int16_t type, whence; int32_t start, len, pid; } Flock32;
typedef struct __attribute__((packed)) { int16_t type, whence; int64_t start, len; int32_t pid; } Flock64Packed;
typedef struct { int16_t type, whence; int64_t start, len; int32_t pid; } Flock64;
_Static_assert(sizeof(Flock32) == 16 && sizeof(Flock64Packed) == 24 && sizeof(Flock64) == 32, "struct flock");

static GuestSyscallResult fcntl(CompatCall *c, int fcntl64) {
    enum { F_GETLK = 5, F_SETLK = 6, F_SETLKW = 7, F_GETLK64 = 12, F_SETLK64 = 13, F_SETLKW64 = 14,
           F_OFD_GETLK = 36, F_OFD_SETLK = 37, F_OFD_SETLKW = 38 };
    uint32_t cmd = (uint32_t)c->a[1];
    int wide64 = (fcntl64 && cmd >= F_GETLK64 && cmd <= F_SETLKW64) || (cmd >= F_OFD_GETLK && cmd <= F_OFD_SETLKW);
    int narrow = cmd >= F_GETLK && cmd <= F_SETLKW;
    if (!wide64 && !narrow) {
        if (!fcntl64 && cmd >= F_GETLK64 && cmd <= F_SETLKW64) return value(-LINUX_EINVAL);
        return sys(c, COMPAT_NR_FCNTL, sx(c->a[0]), cmd, c->a[2], 0, 0, 0);
    }
    uint32_t wide_cmd = cmd >= F_GETLK64 && cmd <= F_SETLKW64 ? cmd - F_GETLK64 + F_GETLK : cmd;
    int packed = c->abi->flock64_packed;
    Flock64 lock;
    if (wide64 && packed) {
        Flock64Packed p;
        if (in(c, c->a[2], &p, sizeof(p))) return value(-LINUX_EFAULT);
        lock = (Flock64){p.type, p.whence, p.start, p.len, p.pid};
    } else if (wide64) {
        Flock64 n;
        if (in(c, c->a[2], &n, sizeof(n))) return value(-LINUX_EFAULT);
        lock = (Flock64){n.type, n.whence, n.start, n.len, n.pid};
    } else {
        Flock32 n;
        if (in(c, c->a[2], &n, sizeof(n))) return value(-LINUX_EFAULT);
        lock = (Flock64){n.type, n.whence, n.start, n.len, n.pid};
    }
    uint64_t wide = put(c, &lock, sizeof(lock));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_FCNTL, sx(c->a[0]), wide_cmd, wide, 0, 0, 0);
    if (failed(r) || (wide_cmd != F_GETLK && wide_cmd != F_OFD_GETLK)) return r;
    if (in(c, wide, &lock, sizeof(lock))) return value(-LINUX_EFAULT);
    if (wide64 && packed) {
        Flock64Packed p = {lock.type, lock.whence, lock.start, lock.len, lock.pid};
        return out(c, c->a[2], &p, sizeof(p)) ? value(-LINUX_EFAULT) : r;
    }
    if (wide64) {
        Flock64 n = {lock.type, lock.whence, lock.start, lock.len, lock.pid};
        return out(c, c->a[2], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
    }
    if (lock.start != (int32_t)lock.start || lock.len != (int32_t)lock.len) return value(-LINUX_EOVERFLOW);
    Flock32 n = {lock.type, lock.whence, (int32_t)lock.start, (int32_t)lock.len, lock.pid};
    return out(c, c->a[2], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_fcntl(CompatCall *c) { return fcntl(c, 0); }
GuestSyscallResult compat_sys_fcntl64(CompatCall *c) { return fcntl(c, 1); }

// getdents: getdents64's records into the caller's buffer, then rewritten in place as the 32-bit
// struct linux_dirent (each smaller than the record it comes from).
GuestSyscallResult compat_sys_getdents(CompatCall *c) {
    uint64_t buffer = c->a[1], size = c->a[2];
    GuestSyscallResult r = sys(c, COMPAT_NR_GETDENTS64, sx(c->a[0]), buffer, size, 0, 0, 0);
    if (failed(r) || !r.value) return r;
    unsigned char bytes[32768];
    uint64_t total = (uint64_t)r.value, done = 0, written = 0;
    while (done < total) {
        uint64_t piece = total - done < sizeof(bytes) ? total - done : sizeof(bytes);
        if (in(c, buffer + done, bytes, piece)) return value(-LINUX_EFAULT);
        size_t at = 0;
        while (at + 19 <= piece) {
            uint64_t ino, off;
            uint16_t reclen;
            memcpy(&ino, bytes + at, 8);
            memcpy(&off, bytes + at + 8, 8);
            memcpy(&reclen, bytes + at + 16, 2);
            if (!reclen || at + reclen > piece) break;
            unsigned char type = bytes[at + 18];
            const char *name = (const char *)bytes + at + 19;
            size_t length = strnlen(name, reclen - 19);
            // Linux's compat_filldir: an inode number that does not fit is EOVERFLOW; the offset,
            // a cookie the next call is given back, is cut to 32 bits.
            if (ino >> 32) return value(-LINUX_EOVERFLOW);
            uint16_t narrow = (uint16_t)((10 + length + 2 + 3) & ~(size_t)3);
            unsigned char record[300] = {0};
            uint32_t ino32 = (uint32_t)ino, off32 = (uint32_t)off;
            memcpy(record, &ino32, 4);
            memcpy(record + 4, &off32, 4);
            memcpy(record + 8, &narrow, 2);
            memcpy(record + 10, name, length);
            record[narrow - 1] = type;
            if (out(c, buffer + written, record, narrow)) return value(-LINUX_EFAULT);
            written += narrow;
            at += reclen;
        }
        if (!at) break;
        done += at;
    }
    return value((int64_t)written);
}

// select's fd_sets: the 32-bit ones are arrays of 32-bit words, ceil(n/32) of them; the native
// ones of 64-bit words. The bits are the same, little-endian; the sizes differ.
static int fdset_in(CompatCall *c, uint64_t from, uint64_t n, uint64_t *to) {
    *to = 0;
    if (!from) return 0;
    size_t narrow = ((n + 31) / 32) * 4, wide = ((n + 63) / 64) * 8;
    unsigned char bytes[1024 / 8 * 16] = {0};
    if (wide > sizeof(bytes)) return -LINUX_EINVAL;
    if (narrow && in(c, from, bytes, narrow)) return -LINUX_EFAULT;
    return (*to = put(c, bytes, wide ? wide : 8)) ? 0 : -LINUX_EFAULT;
}

static int fdset_out(CompatCall *c, uint64_t wide_at, uint64_t to, uint64_t n) {
    if (!to) return 0;
    size_t narrow = ((n + 31) / 32) * 4;
    unsigned char bytes[1024 / 8 * 16];
    if (narrow > sizeof(bytes)) return -LINUX_EINVAL;
    if (narrow && (in(c, wide_at, bytes, narrow) || out(c, to, bytes, narrow))) return -LINUX_EFAULT;
    return 0;
}

// select (`pselect` 0: _newselect's struct timeval; else pselect6's timespec, `time64` pselect6_time64's)
// and pselect6's sigset argument {const sigset_t *, size_t}. A native machine without select
// (AArch64) gets pselect6, the timeval as a timespec, as Linux's select is its do_select with one.
GuestSyscallResult compat_select(CompatCall *c, int pselect, int time64) {
    uint64_t n = (uint32_t)c->a[0];
    if ((int32_t)c->a[0] < 0) return value(-LINUX_EINVAL);
    int through_pselect = pselect || !compat_has(c, COMPAT_NR_SELECT);
    uint64_t sets[3];
    for (int i = 0; i < 3; ++i) {
        int error = fdset_in(c, c->a[1 + i], n, &sets[i]);
        if (error) return value(error);
    }
    uint64_t timeout = 0;
    if (c->a[4]) {
        int error = 0;
        if (!pselect && !through_pselect) error = timeval_in(c, c->a[4], &timeout, 1);
        else if (!pselect) { // a timeval as a timespec (Linux's poll_select_set_timeout)
            Timeval32 t;
            if (in(c, c->a[4], &t, sizeof(t))) return value(-LINUX_EFAULT);
            Timespec64 w = {(int64_t)t.sec + t.usec / 1000000, (int64_t)(t.usec % 1000000) * 1000};
            if (!(timeout = put(c, &w, sizeof(w)))) error = -LINUX_EFAULT;
        } else if (time64) timeout = c->a[4];
        else error = timespec_in(c, c->a[4], &timeout);
        if (error) return value(error);
    }
    uint64_t sigset = 0;
    if (pselect && c->a[5]) {
        uint32_t pair[2];
        if (in(c, c->a[5], pair, sizeof(pair))) return value(-LINUX_EFAULT);
        uint64_t wide[2] = {pair[0], pair[1]};
        if (!(sigset = put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = through_pselect ? sys(c, COMPAT_NR_PSELECT6, n, sets[0], sets[1], sets[2], timeout, sigset)
                                           : sys(c, COMPAT_NR_SELECT, n, sets[0], sets[1], sets[2], timeout, 0);
    if (r.exited || (r.value < 0 && r.value != -LINUX_EINTR)) return r;
    for (int i = 0; i < 3 && r.value >= 0; ++i)
        if (sets[i] && fdset_out(c, sets[i], c->a[1 + i], n)) return value(-LINUX_EFAULT);
    // Linux writes the time left back, for select and pselect6 alike.
    if (timeout && !time64) {
        int error;
        if (pselect) error = timespec_out(c, timeout, c->a[4]);
        else if (!through_pselect) error = timeval_out(c, timeout, c->a[4], 1);
        else {
            Timespec64 w;
            error = in(c, timeout, &w, sizeof(w));
            Timeval32 t = {(int32_t)w.sec, (int32_t)(w.nsec / 1000)};
            if (!error) error = out(c, c->a[4], &t, sizeof(t));
        }
        if (error) return value(error);
    }
    return r;
}

GuestSyscallResult compat_sys_newselect(CompatCall *c) { return compat_select(c, 0, 0); }
GuestSyscallResult compat_sys_pselect6(CompatCall *c) { return compat_select(c, 1, 0); }
GuestSyscallResult compat_sys_pselect6_time64(CompatCall *c) { return compat_select(c, 1, 1); }

GuestSyscallResult compat_sys_ppoll(CompatCall *c) { // ppoll(fds, n, struct timespec *, sigset, size)
    uint64_t timeout = 0;
    if (c->a[2] && timespec_in(c, c->a[2], &timeout)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_PPOLL, c->a[0], c->a[1], timeout, c->a[3], c->a[4], 0);
    if (timeout && !r.exited && timespec_out(c, timeout, c->a[2])) return value(-LINUX_EFAULT);
    return r;
}

// ---- Signals ------------------------------------------------------------------------------------

// struct compat_sigaction and struct compat_old_sigaction, the same on IA-32 and ARM (both have
// SA_RESTORER).
typedef struct { uint32_t handler, flags, restorer, mask[2]; } SigAction32;
typedef struct { uint32_t handler, mask, flags, restorer; } OldSigAction32;
typedef struct { uint32_t sp; int32_t flags; uint32_t size; } Stack32;

static GuestSyscallResult compat_sigaction(CompatCall *c, int old) {
    uint64_t act = 0, oact = 0;
    if (c->a[1]) {
        LinuxSigAction wide;
        if (old) {
            OldSigAction32 a;
            if (in(c, c->a[1], &a, sizeof(a))) return value(-LINUX_EFAULT);
            wide = (LinuxSigAction){a.handler, a.flags, a.restorer, a.mask};
        } else {
            SigAction32 a;
            if (in(c, c->a[1], &a, sizeof(a))) return value(-LINUX_EFAULT);
            wide = (LinuxSigAction){a.handler, a.flags, a.restorer, a.mask[0] | (uint64_t)a.mask[1] << 32};
        }
        if (!(act = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    if (c->a[2] && !(oact = scratch(c, sizeof(LinuxSigAction)))) return value(-LINUX_EFAULT);
    if (!old && c->a[3] != 8) return value(-LINUX_EINVAL);
    GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGACTION, sx(c->a[0]), act, oact, 8, 0, 0);
    if (failed(r) || !oact) return r;
    LinuxSigAction wide;
    if (in(c, oact, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
    int error;
    if (old) {
        OldSigAction32 a = {(uint32_t)wide.handler, (uint32_t)wide.mask, (uint32_t)wide.flags, (uint32_t)wide.restorer};
        error = out(c, c->a[2], &a, sizeof(a));
    } else {
        SigAction32 a = {(uint32_t)wide.handler, (uint32_t)wide.flags, (uint32_t)wide.restorer,
                         {(uint32_t)wide.mask, (uint32_t)(wide.mask >> 32)}};
        error = out(c, c->a[2], &a, sizeof(a));
    }
    return error ? value(error) : r;
}

GuestSyscallResult compat_sys_sigaction(CompatCall *c) { return compat_sigaction(c, 1); }
GuestSyscallResult compat_sys_rt_sigaction(CompatCall *c) { return compat_sigaction(c, 0); }

// sigprocmask on the old 32-bit masks: the low word changes, the high one stays.
GuestSyscallResult compat_sys_sigprocmask(CompatCall *c) {
    uint64_t set = 0, old = c->a[2] ? scratch(c, 8) : 0;
    if (c->a[2] && !old) return value(-LINUX_EFAULT);
    if (c->a[1]) {
        uint32_t narrow;
        if (in(c, c->a[1], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        uint64_t wide = narrow;
        if (!(set = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    // SIG_SETMASK of the low word keeps the high one: as Linux's sys_sigprocmask, block and
    // unblock work on the word alone, and set replaces only it.
    uint32_t how = (uint32_t)c->a[0];
    if (how == 2 && set) {
        uint64_t current = scratch(c, 8);
        if (!current) return value(-LINUX_EFAULT);
        GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGPROCMASK, 0, 0, current, 8, 0, 0);
        if (failed(r)) return r;
        uint64_t mask, wide;
        if (in(c, current, &mask, 8) || in(c, set, &wide, 8)) return value(-LINUX_EFAULT);
        wide |= mask & ~(uint64_t)0xffffffffu;
        if (out(c, set, &wide, 8)) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGPROCMASK, how, set, old, 8, 0, 0);
    if (failed(r) || !old) return r;
    uint64_t wide;
    if (in(c, old, &wide, 8)) return value(-LINUX_EFAULT);
    uint32_t narrow = (uint32_t)wide;
    return out(c, c->a[2], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
}

// sigsuspend(unused, unused, old mask word): Linux's OLD_SIGSUSPEND3 (IA-32's and ARM's); the high
// word of the mask stays as it is.
GuestSyscallResult compat_sys_sigsuspend(CompatCall *c) {
    uint64_t current = scratch(c, 8);
    if (!current) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGPROCMASK, 0, 0, current, 8, 0, 0);
    if (failed(r)) return r;
    uint64_t mask;
    if (in(c, current, &mask, 8)) return value(-LINUX_EFAULT);
    mask = (mask & ~(uint64_t)0xffffffffu) | (uint32_t)c->a[2];
    if (out(c, current, &mask, 8)) return value(-LINUX_EFAULT);
    return sys(c, COMPAT_NR_RT_SIGSUSPEND, current, 8, 0, 0, 0, 0);
}

GuestSyscallResult compat_sys_sigpending(CompatCall *c) { // sigpending(old word)
    uint64_t wide = scratch(c, 8);
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGPENDING, wide, 8, 0, 0, 0, 0);
    if (failed(r)) return r;
    uint64_t mask;
    if (in(c, wide, &mask, 8)) return value(-LINUX_EFAULT);
    uint32_t narrow = (uint32_t)mask;
    return out(c, c->a[0], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_sigaltstack(CompatCall *c) {
    uint64_t ss = 0, old = c->a[1] ? scratch(c, sizeof(LinuxStackT)) : 0;
    if (c->a[1] && !old) return value(-LINUX_EFAULT);
    if (c->a[0]) {
        Stack32 s;
        if (in(c, c->a[0], &s, sizeof(s))) return value(-LINUX_EFAULT);
        LinuxStackT wide = {.ss_sp = s.sp, .ss_flags = s.flags, .ss_size = s.size};
        if (!(ss = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = sys(c, COMPAT_NR_SIGALTSTACK, ss, old, 0, 0, 0, 0);
    if (failed(r) || !old) return r;
    LinuxStackT wide;
    if (in(c, old, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
    Stack32 s = {(uint32_t)wide.ss_sp, wide.ss_flags, (uint32_t)wide.ss_size};
    return out(c, c->a[1], &s, sizeof(s)) ? value(-LINUX_EFAULT) : r;
}

// A siginfo_t argument in (rt_sigqueueinfo and its kin: `slot`).
static GuestSyscallResult with_siginfo_in(CompatCall *c, CompatNative which, int slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    for (int i = 0; i < slot; ++i) args[i] = sx(args[i]);
    if (c->a[slot]) {
        LinuxSigInfo32 narrow;
        LinuxSigInfo wide;
        if (in(c, c->a[slot], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        kernel_siginfo_from_compat(&narrow, &wide, 0);
        if (!(args[slot] = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    return sys(c, which, args[0], args[1], args[2], args[3], args[4], args[5]);
}

GuestSyscallResult compat_sys_rt_sigqueueinfo(CompatCall *c) { return with_siginfo_in(c, COMPAT_NR_RT_SIGQUEUEINFO, 2); }
GuestSyscallResult compat_sys_rt_tgsigqueueinfo(CompatCall *c) { return with_siginfo_in(c, COMPAT_NR_RT_TGSIGQUEUEINFO, 3); }
GuestSyscallResult compat_sys_pidfd_send_signal(CompatCall *c) { return with_siginfo_in(c, COMPAT_NR_PIDFD_SEND_SIGNAL, 2); }

static int siginfo_out(CompatCall *c, uint64_t wide_at, uint64_t to, int child_event) {
    LinuxSigInfo wide;
    LinuxSigInfo32 narrow;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    kernel_siginfo_to_compat(&wide, &narrow, child_event);
    return out(c, to, &narrow, sizeof(narrow));
}

static GuestSyscallResult compat_sigtimedwait(CompatCall *c, int time64) {
    uint64_t info = c->a[1] ? scratch(c, sizeof(LinuxSigInfo)) : 0, timeout = c->a[2];
    if (c->a[1] && !info) return value(-LINUX_EFAULT);
    if (timeout && !time64 && timespec_in(c, c->a[2], &timeout)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_RT_SIGTIMEDWAIT, c->a[0], info, timeout, c->a[3], 0, 0);
    if (failed(r) || !info) return r;
    return siginfo_out(c, info, c->a[1], 0) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_rt_sigtimedwait(CompatCall *c) { return compat_sigtimedwait(c, 0); }
GuestSyscallResult compat_sys_rt_sigtimedwait_time64(CompatCall *c) { return compat_sigtimedwait(c, 1); }

// sigreturn and rt_sigreturn: the ABI's frames (GuestAbi.signal_frame_pop_legacy and signal_frame_pop
// of the program's ABI, abi/*/).
GuestSyscallResult compat_sys_sigreturn(CompatCall *c) { return value(kernel_sigreturn_legacy(c->task)); }
GuestSyscallResult compat_sys_rt_sigreturn(CompatCall *c) { return value(kernel_sigreturn(c->task)); }

// ---- Processes ----------------------------------------------------------------------------------

typedef struct {
    Timeval32 utime, stime;
    int32_t rest[14];
} Rusage32;
typedef struct {
    Timeval64 utime, stime;
    int64_t rest[14];
} Rusage64;

static int rusage_out(CompatCall *c, uint64_t wide_at, uint64_t to) {
    Rusage64 w;
    if (in(c, wide_at, &w, sizeof(w))) return -LINUX_EFAULT;
    Rusage32 n = {{(int32_t)w.utime.sec, (int32_t)w.utime.usec}, {(int32_t)w.stime.sec, (int32_t)w.stime.usec}, {0}};
    for (int i = 0; i < 14; ++i) n.rest[i] = (int32_t)w.rest[i];
    return out(c, to, &n, sizeof(n));
}

GuestSyscallResult compat_wait4(CompatCall *c, uint64_t pid, uint64_t status, uint64_t options, uint64_t usage) {
    uint64_t wide = usage ? scratch(c, sizeof(Rusage64)) : 0;
    if (usage && !wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_WAIT4, sx(pid), status, options, wide, 0, 0);
    if (failed(r) || !usage || !r.value) return r;
    return rusage_out(c, wide, usage) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_wait4(CompatCall *c) { return compat_wait4(c, c->a[0], c->a[1], c->a[2], c->a[3]); }

GuestSyscallResult compat_sys_waitid(CompatCall *c) {
    uint64_t info = c->a[2] ? scratch(c, sizeof(LinuxSigInfo)) : 0, usage = c->a[4] ? scratch(c, sizeof(Rusage64)) : 0;
    if ((c->a[2] && !info) || (c->a[4] && !usage)) return value(-LINUX_EFAULT);
    if (info) {
        LinuxSigInfo zero = {0}; // a WNOHANG with nothing to report leaves si_pid 0
        if (out(c, info, &zero, sizeof(zero))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = sys(c, COMPAT_NR_WAITID, c->a[0], sx(c->a[1]), info, c->a[3], usage, 0);
    if (failed(r)) return r;
    if (info && siginfo_out(c, info, c->a[2], 1)) return value(-LINUX_EFAULT);
    if (usage && rusage_out(c, usage, c->a[4])) return value(-LINUX_EFAULT);
    return r;
}

GuestSyscallResult compat_sys_getrusage(CompatCall *c) {
    uint64_t wide = scratch(c, sizeof(Rusage64));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_GETRUSAGE, sx(c->a[0]), wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    return rusage_out(c, wide, c->a[1]) ? value(-LINUX_EFAULT) : r;
}

// struct compat_rlimit: RLIM_INFINITY is 0xffffffff (COMPAT_RLIM_INFINITY of IA-32 and arm64 alike).
typedef struct { uint32_t cur, max; } Rlimit32;

GuestSyscallResult compat_sys_getrlimit(CompatCall *c) {
    uint64_t wide = scratch(c, 16);
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_GETRLIMIT, c->a[0], wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    uint64_t limit[2];
    if (in(c, wide, limit, sizeof(limit))) return value(-LINUX_EFAULT);
    Rlimit32 n = {limit[0] > 0xffffffffu ? 0xffffffffu : (uint32_t)limit[0],
                  limit[1] > 0xffffffffu ? 0xffffffffu : (uint32_t)limit[1]};
    return out(c, c->a[1], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

GuestSyscallResult compat_sys_setrlimit(CompatCall *c) {
    Rlimit32 n;
    if (in(c, c->a[1], &n, sizeof(n))) return value(-LINUX_EFAULT);
    uint64_t limit[2] = {n.cur == 0xffffffffu ? UINT64_MAX : n.cur, n.max == 0xffffffffu ? UINT64_MAX : n.max};
    uint64_t wide = put(c, limit, sizeof(limit));
    return wide ? sys(c, COMPAT_NR_SETRLIMIT, c->a[0], wide, 0, 0, 0, 0) : value(-LINUX_EFAULT);
}

typedef struct {
    int32_t uptime;
    uint32_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t totalhigh, freehigh, mem_unit;
    char reserved[8];
} Sysinfo32;
typedef struct {
    int64_t uptime;
    uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    char reserved[4];
} Sysinfo64;
_Static_assert(sizeof(Sysinfo32) == 64 && sizeof(Sysinfo64) == 112, "struct sysinfo");

// sysinfo: Linux's compat_sysinfo scales the memory counts by a larger mem_unit until they fit.
GuestSyscallResult compat_sys_sysinfo(CompatCall *c) {
    uint64_t wide = scratch(c, sizeof(Sysinfo64));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_SYSINFO, wide, 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    Sysinfo64 s;
    if (in(c, wide, &s, sizeof(s))) return value(-LINUX_EFAULT);
    uint64_t counts = s.totalram | s.freeram | s.sharedram | s.bufferram | s.totalswap | s.freeswap | s.totalhigh |
                      s.freehigh;
    unsigned shift = 0;
    if (counts >> 32)
        while (s.mem_unit < 4096) s.mem_unit <<= 1, ++shift;
    Sysinfo32 n = {.uptime = (int32_t)s.uptime, .loads = {(uint32_t)s.loads[0], (uint32_t)s.loads[1], (uint32_t)s.loads[2]},
                   .totalram = (uint32_t)(s.totalram >> shift), .freeram = (uint32_t)(s.freeram >> shift),
                   .sharedram = (uint32_t)(s.sharedram >> shift), .bufferram = (uint32_t)(s.bufferram >> shift),
                   .totalswap = (uint32_t)(s.totalswap >> shift), .freeswap = (uint32_t)(s.freeswap >> shift),
                   .procs = s.procs, .totalhigh = (uint32_t)(s.totalhigh >> shift),
                   .freehigh = (uint32_t)(s.freehigh >> shift), .mem_unit = s.mem_unit};
    return out(c, c->a[0], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

// argv and envp are vectors of 32-bit pointers, which the call reads so (KernelTask.compat_call).
GuestSyscallResult compat_sys_execve(CompatCall *c) { return sys(c, COMPAT_NR_EXECVE, c->a[0], c->a[1], c->a[2], 0, 0, 0); }
GuestSyscallResult compat_sys_execveat(CompatCall *c) {
    return sys(c, COMPAT_NR_EXECVEAT, sx(c->a[0]), c->a[1], c->a[2], c->a[3], c->a[4], 0);
}

typedef struct { uint16_t len, pad; uint32_t filter; } Fprog32;

uint64_t compat_fprog_in(CompatCall *c, uint64_t from) { // struct sock_fprog as the native {u16 len; u64 filter}
    Fprog32 narrow;
    if (in(c, from, &narrow, sizeof(narrow))) return 0;
    uint64_t wide[2] = {narrow.len, narrow.filter};
    return put(c, wide, sizeof(wide));
}

GuestSyscallResult compat_sys_seccomp(CompatCall *c) {
    enum { SET_MODE_FILTER = 1 };
    if ((uint32_t)c->a[0] != SET_MODE_FILTER || !c->a[2]) return sys(c, COMPAT_NR_SECCOMP, c->a[0], c->a[1], c->a[2], 0, 0, 0);
    uint64_t wide = compat_fprog_in(c, c->a[2]);
    return wide ? sys(c, COMPAT_NR_SECCOMP, c->a[0], c->a[1], wide, 0, 0, 0) : value(-LINUX_EFAULT);
}

GuestSyscallResult compat_sys_prctl(CompatCall *c) {
    enum { PR_SET_SECCOMP = 22, SECCOMP_MODE_FILTER = 2 };
    if ((uint32_t)c->a[0] == PR_SET_SECCOMP && (uint32_t)c->a[1] == SECCOMP_MODE_FILTER && c->a[2]) {
        uint64_t wide = compat_fprog_in(c, c->a[2]);
        return wide ? sys(c, COMPAT_NR_PRCTL, c->a[0], c->a[1], wide, c->a[3], c->a[4], 0) : value(-LINUX_EFAULT);
    }
    return sys(c, COMPAT_NR_PRCTL, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], 0);
}

// ---- Sockets ------------------------------------------------------------------------------------

typedef struct { uint32_t name, namelen, iov, iovlen, control, controllen, flags; } Msghdr32;
typedef struct {
    uint64_t name;
    uint32_t namelen, pad0;
    uint64_t iov, iovlen, control, controllen;
    int32_t flags, pad1;
} Msghdr64;
_Static_assert(sizeof(Msghdr32) == 28 && sizeof(Msghdr64) == 56, "struct msghdr");

static size_t align4(size_t n) { return (n + 3) & ~(size_t)3; }
static size_t align8(size_t n) { return (n + 7) & ~(size_t)7; }

// The 32-bit control messages (struct compat_cmsghdr {u32 len; s32 level, type}, data aligned to 4)
// as the native ones (u64 len, data aligned to 8), into scratch: Linux's cmsghdr_from_user_compat_to_kern.
static int control_in(CompatCall *c, uint64_t from, uint64_t size, uint64_t *to, uint64_t *to_size) {
    *to = 0, *to_size = 0;
    if (!from || !size) return 0;
    unsigned char narrow[4096], wide[8192];
    if (size > sizeof(narrow)) return -LINUX_ENOBUFS;
    if (in(c, from, narrow, size)) return -LINUX_EFAULT;
    size_t at = 0, written = 0;
    while (at + 12 <= size) {
        uint32_t length;
        int32_t level, type;
        memcpy(&length, narrow + at, 4);
        memcpy(&level, narrow + at + 4, 4);
        memcpy(&type, narrow + at + 8, 4);
        if (length < 12 || at + length > size) return -LINUX_EINVAL;
        size_t data = length - 12, record = align8(16 + data);
        if (written + record > sizeof(wide)) return -LINUX_ENOBUFS;
        uint64_t wide_length = 16 + data;
        memset(wide + written, 0, record);
        memcpy(wide + written, &wide_length, 8);
        memcpy(wide + written + 8, &level, 4);
        memcpy(wide + written + 12, &type, 4);
        memcpy(wide + written + 16, narrow + at + 12, data);
        written += record;
        at += align4(length);
    }
    if (!written) return 0;
    *to_size = written;
    return (*to = put(c, wide, written)) ? 0 : -LINUX_EFAULT;
}

// The native control messages back as 32-bit ones, into the caller's buffer of `room` bytes: its
// length used, and MSG_CTRUNC in *flags where they did not fit (Linux's put_cmsg_compat).
static int control_out(CompatCall *c, uint64_t wide_at, uint64_t wide_size, uint64_t to, uint64_t room, uint32_t *used,
                       int32_t *flags) {
    enum { MSG_CTRUNC = 8 };
    *used = 0;
    if (!wide_size) return 0;
    unsigned char wide[8192], narrow[8192];
    if (wide_size > sizeof(wide)) wide_size = sizeof(wide);
    if (in(c, wide_at, wide, wide_size)) return -LINUX_EFAULT;
    size_t at = 0, written = 0;
    while (at + 16 <= wide_size) {
        uint64_t length;
        int32_t level, type;
        memcpy(&length, wide + at, 8);
        memcpy(&level, wide + at + 8, 4);
        memcpy(&type, wide + at + 12, 4);
        if (length < 16 || at + length > wide_size) break;
        size_t data = (size_t)length - 16, record = 12 + data;
        if (written + record > room || written + align4(record) > sizeof(narrow)) {
            *flags |= MSG_CTRUNC;
            break;
        }
        uint32_t narrow_length = (uint32_t)record;
        memset(narrow + written, 0, align4(record));
        memcpy(narrow + written, &narrow_length, 4);
        memcpy(narrow + written + 4, &level, 4);
        memcpy(narrow + written + 8, &type, 4);
        memcpy(narrow + written + 12, wide + at + 16, data);
        written += align4(record) <= room ? align4(record) : record;
        at += align8((size_t)length);
    }
    if (written && out(c, to, narrow, written)) return -LINUX_EFAULT;
    *used = (uint32_t)written;
    return 0;
}

// A struct msghdr in the 32-bit layout as the native one, with its iovec and control messages, in
// scratch. Into *wide_at when it is not 0 (an element of a vector of them), else into scratch of its own.
static int msghdr_in(CompatCall *c, uint64_t from, Msghdr32 *narrow, uint64_t *wide_at, int receiving) {
    if (in(c, from, narrow, sizeof(*narrow))) return -LINUX_EFAULT;
    Msghdr64 wide = {.name = narrow->name, .namelen = narrow->namelen, .iovlen = narrow->iovlen,
                     .flags = (int32_t)narrow->flags};
    int error = compat_iovec_in(c, narrow->iov, narrow->iovlen, &wide.iov);
    if (error) return error;
    if (receiving) {
        // Room for the control messages as native ones: each record can grow by 4 bytes, and 8 for alignment.
        uint64_t room = narrow->controllen ? narrow->controllen * 2 + 64 : 0;
        if (room && !(wide.control = scratch(c, room))) return -LINUX_EFAULT;
        wide.controllen = room;
    } else {
        error = control_in(c, narrow->control, narrow->controllen, &wide.control, &wide.controllen);
        if (error) return error;
    }
    if (*wide_at) return out(c, *wide_at, &wide, sizeof(wide));
    return (*wide_at = put(c, &wide, sizeof(wide))) ? 0 : -LINUX_EFAULT;
}

// After recvmsg: the name's length, the flags and the control messages back into the 32-bit msghdr.
static int msghdr_out(CompatCall *c, uint64_t wide_at, uint64_t to, const Msghdr32 *narrow) {
    Msghdr64 wide;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    Msghdr32 back = *narrow;
    back.namelen = wide.namelen;
    int32_t flags = wide.flags;
    uint32_t used = 0;
    int error = control_out(c, wide.control, wide.controllen, narrow->control, narrow->controllen, &used, &flags);
    if (error) return error;
    back.controllen = used;
    back.flags = (uint32_t)flags;
    return out(c, to, &back, sizeof(back));
}

GuestSyscallResult compat_sendmsg(CompatCall *c, uint64_t fd, uint64_t message, uint64_t flags) {
    Msghdr32 narrow;
    uint64_t wide = 0;
    int error = msghdr_in(c, message, &narrow, &wide, 0);
    return error ? value(error) : sys(c, COMPAT_NR_SENDMSG, sx(fd), wide, flags, 0, 0, 0);
}

GuestSyscallResult compat_recvmsg(CompatCall *c, uint64_t fd, uint64_t message, uint64_t flags) {
    Msghdr32 narrow;
    uint64_t wide = 0;
    int error = msghdr_in(c, message, &narrow, &wide, 1);
    if (error) return value(error);
    GuestSyscallResult r = sys(c, COMPAT_NR_RECVMSG, sx(fd), wide, flags, 0, 0, 0);
    if (failed(r)) return r;
    error = msghdr_out(c, wide, message, &narrow);
    return error ? value(error) : r;
}

// sendmmsg and recvmmsg: the 32-bit vector of struct mmsghdr (a msghdr and its length, 32 bytes) as
// the native one (64), one native call, which goes on where it waited (a stream that takes a
// message in parts) as Linux's does; then each message's length, and what recvmsg gives back, in
// the 32-bit layout. recvmmsg's timeout is a struct timespec (`time64`: __kernel_timespec, as the native one).
enum { MMSG_NARROW = 32, MMSG_WIDE = 64 };

// Messages [from, to) are done: their lengths, and what recvmsg gave back, into the 32-bit vector.
static int mmsg_out(CompatCall *c, uint64_t wide, uint64_t vector, uint64_t from, uint64_t to, int receiving) {
    for (uint64_t i = from; i < to; ++i) {
        uint32_t length;
        if (in(c, wide + i * MMSG_WIDE + 56, &length, sizeof(length)) ||
            out(c, vector + i * MMSG_NARROW + 28, &length, sizeof(length)))
            return -LINUX_EFAULT;
        if (!receiving) continue;
        Msghdr32 narrow;
        int error = in(c, vector + i * MMSG_NARROW, &narrow, sizeof(narrow));
        if (!error) error = msghdr_out(c, wide + i * MMSG_WIDE, vector + i * MMSG_NARROW, &narrow);
        if (error) return error;
    }
    return 0;
}

// A batch that parks (core/event/park.h, "parts") runs again from the message it waited in, the
// ones before it done for good: those are written back as it parks, and the vector is built again
// from the 32-bit one, their lengths included, so that what is written back again is what was.
GuestSyscallResult compat_mmsg(CompatCall *c, uint64_t fd, uint64_t vector, uint64_t count, uint64_t flags,
                               uint64_t timeout, int receiving, int time64) {
    enum { UIO_MAXIOV = 1024 };
    if (count > UIO_MAXIOV) count = UIO_MAXIOV;
    uint64_t wide = count ? scratch(c, count * MMSG_WIDE) : 0, wide_timeout = timeout;
    if (count && !wide) return value(-LINUX_EFAULT);
    for (uint64_t i = 0; i < count; ++i) {
        Msghdr32 narrow;
        uint64_t at = wide + i * MMSG_WIDE;
        int error = msghdr_in(c, vector + i * MMSG_NARROW, &narrow, &at, receiving);
        uint32_t length[2] = {0, 0};
        if (!error) error = in(c, vector + i * MMSG_NARROW + 28, &length[0], sizeof(length[0]));
        if (!error) error = out(c, at + 56, length, sizeof(length));
        if (error) return value(error);
    }
    if (receiving && timeout && !time64 && timespec_in(c, timeout, &wide_timeout)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = receiving ? sys(c, COMPAT_NR_RECVMMSG, sx(fd), wide, count, flags, wide_timeout, 0)
                                     : sys(c, COMPAT_NR_SENDMMSG, sx(fd), wide, count, flags, 0, 0);
    if (!r.exited && r.value == KERNEL_PARK) {
        uint64_t done = c->task->park.part < count ? c->task->park.part : count;
        int error = mmsg_out(c, wide, vector, 0, done, receiving);
        return error ? value(error) : r;
    }
    if (failed(r)) return r;
    int error = mmsg_out(c, wide, vector, 0, (uint64_t)r.value, receiving);
    if (!error && receiving && timeout && !time64) error = timespec_out(c, wide_timeout, timeout);
    return error ? value(error) : r;
}

GuestSyscallResult compat_setsockopt(CompatCall *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                     uint64_t length) {
    enum { SOL_SOCKET = 1, SO_RCVTIMEO = 20, SO_SNDTIMEO = 21, SO_ATTACH_FILTER = 26, SO_ATTACH_REUSEPORT_CBPF = 51 };
    if ((uint32_t)level == SOL_SOCKET && ((uint32_t)name == SO_RCVTIMEO || (uint32_t)name == SO_SNDTIMEO)) {
        if (length < sizeof(Timeval32)) return value(-LINUX_EINVAL);
        uint64_t wide;
        if (timeval_in(c, value_at, &wide, 1)) return value(-LINUX_EFAULT);
        return sys(c, COMPAT_NR_SETSOCKOPT, sx(fd), level, name, wide, sizeof(Timeval64), 0);
    }
    if ((uint32_t)level == SOL_SOCKET && ((uint32_t)name == SO_ATTACH_FILTER || (uint32_t)name == SO_ATTACH_REUSEPORT_CBPF)) {
        if (length < sizeof(Fprog32)) return value(-LINUX_EINVAL);
        uint64_t wide = compat_fprog_in(c, value_at);
        return wide ? sys(c, COMPAT_NR_SETSOCKOPT, sx(fd), level, name, wide, 16, 0) : value(-LINUX_EFAULT);
    }
    return sys(c, COMPAT_NR_SETSOCKOPT, sx(fd), level, name, value_at, length, 0);
}

GuestSyscallResult compat_getsockopt(CompatCall *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                     uint64_t length_at) {
    enum { SOL_SOCKET = 1, SO_RCVTIMEO = 20, SO_SNDTIMEO = 21 };
    if ((uint32_t)level != SOL_SOCKET || ((uint32_t)name != SO_RCVTIMEO && (uint32_t)name != SO_SNDTIMEO))
        return sys(c, COMPAT_NR_GETSOCKOPT, sx(fd), level, name, value_at, length_at, 0);
    uint32_t length;
    if (in(c, length_at, &length, sizeof(length))) return value(-LINUX_EFAULT);
    if (length < sizeof(Timeval32)) return value(-LINUX_EINVAL);
    uint32_t wide_length = sizeof(Timeval64);
    uint64_t wide = scratch(c, sizeof(Timeval64)), wide_length_at = put(c, &wide_length, sizeof(wide_length));
    if (!wide || !wide_length_at) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_GETSOCKOPT, sx(fd), level, name, wide, wide_length_at, 0);
    if (failed(r)) return r;
    length = sizeof(Timeval32);
    if (timeval_out(c, wide, value_at, 1) || out(c, length_at, &length, sizeof(length))) return value(-LINUX_EFAULT);
    return r;
}

GuestSyscallResult compat_sys_sendmsg(CompatCall *c) { return compat_sendmsg(c, c->a[0], c->a[1], c->a[2]); }
GuestSyscallResult compat_sys_recvmsg(CompatCall *c) { return compat_recvmsg(c, c->a[0], c->a[1], c->a[2]); }
GuestSyscallResult compat_sys_sendmmsg(CompatCall *c) { return compat_mmsg(c, c->a[0], c->a[1], c->a[2], c->a[3], 0, 0, 0); }
GuestSyscallResult compat_sys_recvmmsg(CompatCall *c) {
    return compat_mmsg(c, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], 1, 0);
}
GuestSyscallResult compat_sys_recvmmsg_time64(CompatCall *c) {
    return compat_mmsg(c, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], 1, 1);
}
GuestSyscallResult compat_sys_setsockopt(CompatCall *c) {
    return compat_setsockopt(c, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4]);
}
GuestSyscallResult compat_sys_getsockopt(CompatCall *c) {
    return compat_getsockopt(c, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4]);
}

// ---- System V IPC -------------------------------------------------------------------------------
//
// The structures of IPC_STAT and IPC_SET are those of IPC_64 (struct compat_ipc64_perm and the
// compat *64_ds after it: 32-bit longs, each time in two words, the same on IA-32 and ARM), which C
// libraries ask for; the older layouts, of a cmd without IPC_64, are not converted (EINVAL,
// refactor/57-ia32.md). A message's mtype is a 32-bit long.

enum {
    IPC_64 = 0x100, IPC_SET = 1, IPC_STAT = 2, IPC_INFO = 3,
    SEM_STAT = 18, SEM_INFO = 19, SEM_STAT_ANY = 20,
    MSG_STAT = 11, MSG_INFO = 12, MSG_STAT_ANY = 13,
    SHM_STAT = 13, SHM_INFO = 14, SHM_STAT_ANY = 15,
};

typedef struct { int32_t key; uint32_t uid, gid, cuid, cgid; uint16_t mode, pad1, seq, pad2; uint32_t unused[2]; } Perm32;
typedef struct { int32_t key; uint32_t uid, gid, cuid, cgid; uint16_t mode, pad1, seq, pad2; uint64_t unused[2]; } Perm64;
_Static_assert(sizeof(Perm32) == 36 && sizeof(Perm64) == 48, "struct ipc64_perm");

static Perm32 perm_narrow(const Perm64 *w) {
    return (Perm32){w->key, w->uid, w->gid, w->cuid, w->cgid, w->mode, 0, w->seq, 0, {0, 0}};
}
static Perm64 perm_wide(const Perm32 *n) {
    return (Perm64){n->key, n->uid, n->gid, n->cuid, n->cgid, n->mode, 0, n->seq, 0, {0, 0}};
}

// The native structure of each kind's IPC_STAT, and the 32-bit one, as words: the perm, then each
// field a long (32-bit: one word; a time two, the second its high half), an int, or a word the
// native one has and the 32-bit one not (x86-64's semid64_ds's after each time,
// arch/x86/include/uapi/asm/sembuf.h; asm-generic's, AArch64's, has none).
enum { F_LONG = 1, F_TIME = 2, F_INT = 3, F_PAD = 4 };
static const unsigned char sem_fields_x86_64[] = {F_TIME, F_PAD, F_TIME, F_PAD, F_LONG, F_LONG, F_LONG};
static const unsigned char sem_fields_generic[] = {F_TIME, F_TIME, F_LONG, F_LONG, F_LONG};
static const unsigned char msg_fields[] = {F_TIME, F_TIME, F_TIME, F_LONG, F_LONG, F_LONG, F_INT, F_INT, F_LONG, F_LONG};
static const unsigned char shm_fields[] = {F_LONG, F_TIME, F_TIME, F_TIME, F_INT, F_INT, F_LONG, F_LONG, F_LONG};

// A *64_ds between layouts: `to_narrow`, the native one at `wide` into the 32-bit one at `narrow`; else back.
static void ipc_ds_convert(unsigned char *wide, unsigned char *narrow, const unsigned char *fields, size_t count,
                           int to_narrow) {
    if (to_narrow) {
        Perm64 w;
        memcpy(&w, wide, sizeof(w));
        Perm32 p = perm_narrow(&w);
        memcpy(narrow, &p, sizeof(p));
    } else {
        Perm32 p;
        memcpy(&p, narrow, sizeof(p));
        Perm64 w = perm_wide(&p);
        memcpy(wide, &w, sizeof(w));
    }
    size_t at_w = sizeof(Perm64), at_n = sizeof(Perm32);
    for (size_t i = 0; i < count; ++i) {
        if (fields[i] == F_INT) {
            if (to_narrow) memcpy(narrow + at_n, wide + at_w, 4);
            else memcpy(wide + at_w, narrow + at_n, 4);
            at_w += 4, at_n += 4;
            continue;
        }
        if (fields[i] == F_PAD) {
            at_w += 8;
            continue;
        }
        uint64_t v = 0;
        if (to_narrow) {
            memcpy(&v, wide + at_w, 8);
            uint32_t low = (uint32_t)v, high = (uint32_t)(v >> 32);
            memcpy(narrow + at_n, &low, 4);
            if (fields[i] == F_TIME) memcpy(narrow + at_n + 4, &high, 4);
        } else {
            uint32_t low = 0, high = 0;
            memcpy(&low, narrow + at_n, 4);
            if (fields[i] == F_TIME) memcpy(&high, narrow + at_n + 4, 4);
            v = (uint64_t)high << 32 | low;
            memcpy(wide + at_w, &v, 8);
        }
        at_w += 8, at_n += fields[i] == F_TIME ? 8 : 4;
    }
}

// semctl, msgctl, shmctl (`kind` 's', 'm', 'h'): `buffer` is the structure, or for semctl the
// union semun's 32-bit value, whose pointer is the structure for the STAT and SET commands.
GuestSyscallResult compat_ipcctl(CompatCall *c, char kind, uint64_t id, uint64_t semnum, uint64_t cmd_raw,
                                 uint64_t buffer) {
    uint32_t cmd = (uint32_t)cmd_raw & ~(uint32_t)IPC_64;
    int sem_pad = c->abi->native == GUEST_X86_64;
    const unsigned char *sem_fields = sem_pad ? sem_fields_x86_64 : sem_fields_generic;
    size_t sem_count = sem_pad ? sizeof(sem_fields_x86_64) : sizeof(sem_fields_generic);
    const unsigned char *fields = kind == 's' ? sem_fields : kind == 'm' ? msg_fields : shm_fields;
    size_t count = kind == 's' ? sem_count : kind == 'm' ? sizeof(msg_fields) : sizeof(shm_fields);
    size_t wide_size = kind == 's' ? (sem_pad ? 104 : 88) : kind == 'm' ? 120 : 112;
    size_t narrow_size = kind == 's' ? 64 : kind == 'm' ? 88 : 84;
    int stat = cmd == IPC_STAT || (kind == 's' && (cmd == SEM_STAT || cmd == SEM_STAT_ANY)) ||
               (kind == 'm' && (cmd == MSG_STAT || cmd == MSG_STAT_ANY)) ||
               (kind == 'h' && (cmd == SHM_STAT || cmd == SHM_STAT_ANY));
    // shmctl's IPC_INFO and SHM_INFO: struct shminfo64 (nine longs) and struct shm_info (an int and
    // five longs). The other kinds' are ints alone, the same in both.
    int shm_info = kind == 'h' && (cmd == IPC_INFO || cmd == SHM_INFO);
    CompatNative which = kind == 's' ? COMPAT_NR_SEMCTL : kind == 'm' ? COMPAT_NR_MSGCTL : COMPAT_NR_SHMCTL;
    uint64_t args[4] = {sx(id), kind == 's' ? sx(semnum) : cmd | IPC_64, kind == 's' ? cmd | IPC_64 : buffer, buffer};
    int slot = kind == 's' ? 3 : 2;
    if ((stat || cmd == IPC_SET) && !((uint32_t)cmd_raw & IPC_64)) return value(-LINUX_EINVAL);
    if (!stat && cmd != IPC_SET && !shm_info) return sys(c, which, args[0], args[1], args[2], args[3], 0, 0);
    unsigned char wide[120] = {0}, narrow[88] = {0};
    if (shm_info) wide_size = cmd == IPC_INFO ? 72 : 48;
    uint64_t at = scratch(c, wide_size);
    if (!at) return value(-LINUX_EFAULT);
    if (cmd == IPC_SET) {
        if (in(c, buffer, narrow, narrow_size)) return value(-LINUX_EFAULT);
        ipc_ds_convert(wide, narrow, fields, count, 0);
        if (out(c, at, wide, wide_size)) return value(-LINUX_EFAULT);
    }
    args[slot] = at;
    GuestSyscallResult r = sys(c, which, args[0], args[1], args[2], args[3], 0, 0);
    if (failed(r) || cmd == IPC_SET) return r;
    if (in(c, at, wide, wide_size)) return value(-LINUX_EFAULT);
    if (shm_info) {
        // IPC_INFO: nine longs; SHM_INFO: an int (then padding), five longs.
        uint32_t words[9];
        size_t n = cmd == IPC_INFO ? 9 : 6;
        for (size_t i = 0; i < n; ++i) {
            uint64_t v;
            memcpy(&v, wide + i * 8, 8);
            words[i] = (uint32_t)v;
        }
        return out(c, buffer, words, n * 4) ? value(-LINUX_EFAULT) : r;
    }
    ipc_ds_convert(wide, narrow, fields, count, 1);
    return out(c, buffer, narrow, narrow_size) ? value(-LINUX_EFAULT) : r;
}

// msgsnd: struct msgbuf {long mtype; char mtext[]} with a 32-bit mtype, as the native one in scratch.
GuestSyscallResult compat_msgsnd(CompatCall *c, uint64_t id, uint64_t message, uint64_t size, uint64_t flags) {
    if ((int32_t)size < 0) return value(-LINUX_EINVAL);
    uint64_t at = scratch(c, 8 + size);
    if (!at) return value(-LINUX_EFAULT);
    int32_t type;
    unsigned char bytes[4096];
    if (in(c, message, &type, sizeof(type))) return value(-LINUX_EFAULT);
    int64_t wide_type = type;
    if (out(c, at, &wide_type, sizeof(wide_type))) return value(-LINUX_EFAULT);
    for (uint64_t done = 0; done < size;) {
        size_t piece = size - done < sizeof(bytes) ? (size_t)(size - done) : sizeof(bytes);
        if (in(c, message + 4 + done, bytes, piece) || out(c, at + 8 + done, bytes, piece)) return value(-LINUX_EFAULT);
        done += piece;
    }
    return sys(c, COMPAT_NR_MSGSND, sx(id), at, size, flags, 0, 0);
}

GuestSyscallResult compat_msgrcv(CompatCall *c, uint64_t id, uint64_t message, uint64_t size, uint64_t type,
                                 uint64_t flags) {
    if ((int32_t)size < 0) return value(-LINUX_EINVAL);
    uint64_t at = scratch(c, 8 + size);
    if (!at) return value(-LINUX_EFAULT);
    GuestSyscallResult r = sys(c, COMPAT_NR_MSGRCV, sx(id), at, size, sx(type), flags, 0);
    if (failed(r)) return r;
    int64_t wide_type;
    unsigned char bytes[4096];
    if (in(c, at, &wide_type, sizeof(wide_type))) return value(-LINUX_EFAULT);
    int32_t narrow_type = (int32_t)wide_type;
    if (out(c, message, &narrow_type, sizeof(narrow_type))) return value(-LINUX_EFAULT);
    for (uint64_t done = 0; done < (uint64_t)r.value;) {
        size_t piece = (uint64_t)r.value - done < sizeof(bytes) ? (size_t)((uint64_t)r.value - done) : sizeof(bytes);
        if (in(c, at + 8 + done, bytes, piece) || out(c, message + 4 + done, bytes, piece)) return value(-LINUX_EFAULT);
        done += piece;
    }
    return r;
}

GuestSyscallResult compat_semtimedop(CompatCall *c, uint64_t id, uint64_t ops, uint64_t count, uint64_t timeout) {
    uint64_t wide = 0;
    if (timeout && timespec_in(c, timeout, &wide)) return value(-LINUX_EFAULT);
    return sys(c, COMPAT_NR_SEMTIMEDOP, sx(id), ops, count, wide, 0, 0);
}

GuestSyscallResult compat_sys_semctl(CompatCall *c) { return compat_ipcctl(c, 's', c->a[0], c->a[1], c->a[2], c->a[3]); }
GuestSyscallResult compat_sys_shmctl(CompatCall *c) { return compat_ipcctl(c, 'h', c->a[0], 0, c->a[1], c->a[2]); }
GuestSyscallResult compat_sys_msgctl(CompatCall *c) { return compat_ipcctl(c, 'm', c->a[0], 0, c->a[1], c->a[2]); }
GuestSyscallResult compat_sys_msgsnd(CompatCall *c) { return compat_msgsnd(c, c->a[0], c->a[1], c->a[2], c->a[3]); }
GuestSyscallResult compat_sys_msgrcv(CompatCall *c) { return compat_msgrcv(c, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4]); }
GuestSyscallResult compat_sys_semtimedop(CompatCall *c) { return compat_semtimedop(c, c->a[0], c->a[1], c->a[2], c->a[3]); }
