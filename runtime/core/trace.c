// Tracing of system calls (--trace) and the names of the system calls it shows.
#include "guest.h"
#include "core/event/wake.h"
#include "core/instance/instance.h"
#include "core/instance/record.h"
#include "core/task/clock.h"
#include "core/task/task.h"
#include "core/syscall_compat.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Atomic unsigned trace_active_mask;
static _Atomic int64_t syscall_stats_period_ns;

// ---- System call counts (--debug syscall-stats=SECONDS) ------------------------------------------
//
// What strace -c says of a thread, for the threads of an instance: which calls each makes, how
// often and for how long (wall time inside the call, a wait included), a line per thread and
// period, and what is left as it goes. Each thread counts its own (KernelTask.syscall_stats, made
// at its first call), so no lock is taken; a thread that makes no call says nothing.

enum { STATS_CALLS = 512, STATS_SHOWN = 8 };

typedef struct KernelSyscallStats KernelSyscallStats;
struct KernelSyscallStats {
    int32_t pid;
    int64_t since;
    uint64_t total;
    GuestMachine machine;
    uint32_t calls[STATS_CALLS];
    uint64_t ns[STATS_CALLS];
    uint64_t max_ns[STATS_CALLS];
    // Waits of the calls for the process's address-space lock (kernel_lock_acquire), from 1 us.
    uint64_t mm_waits, mm_wait_ns;
};

void linux_syscall_stats_set(int64_t period_ns) {
    atomic_store_explicit(&syscall_stats_period_ns, period_ns > 0 ? period_ns : 0, memory_order_relaxed);
}

int64_t linux_syscall_stats_period(void) { return atomic_load_explicit(&syscall_stats_period_ns, memory_order_relaxed); }

static void stats_print(const KernelTask *task, GuestMachine machine, KernelSyscallStats *s, int64_t now) {
    char line[1024];
    int n = snprintf(line, sizeof(line), "vmia-syscalls: pid %d tid %d in %.2f s: %llu calls;",
                     task->process ? (int)task->process->pid : 0, (int)task->tid, (double)(now - s->since) / 1e9,
                     (unsigned long long)s->total);
    unsigned shown[STATS_SHOWN];
    size_t count = 0;
    for (; count < STATS_SHOWN; ++count) {
        unsigned best = STATS_CALLS;
        for (unsigned i = 0; i < STATS_CALLS; ++i) {
            int taken = 0;
            for (size_t j = 0; j < count; ++j) taken |= shown[j] == i;
            if (!taken && s->calls[i] && (best == STATS_CALLS || s->calls[i] > s->calls[best])) best = i;
        }
        if (best == STATS_CALLS) break;
        shown[count] = best;
        unsigned category;
        if (n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u %.1fms (max %.2f)",
                          linux_syscall_name(machine, best, &category), s->calls[best], (double)s->ns[best] / 1e6,
                          (double)s->max_ns[best] / 1e6);
    }
    if (s->mm_waits && n > 0 && (size_t)n < sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; mm lock waits %llu %.1fms", (unsigned long long)s->mm_waits,
                      (double)s->mm_wait_ns / 1e6);
    // How its process was woken from other processes: by the relay (fan-outs), or directly.
    KernelWake *wake = task->process && task->process->instance ? task->process->instance->wake : NULL;
    int bell = wake && wake->area ? atomic_load(&wake->doorbell) : -1;
    if (bell >= 0 && n > 0 && (size_t)n < sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; doorbell rings %u fan-outs %u",
                      atomic_load(&wake->area->doorbells[bell].ring), atomic_load(&wake->area->doorbells[bell].fanouts));
    if (n > 0 && (size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
    if (n > 0) {
        line[n] = '\n';
        line[n + 1] = 0;
        fputs(line, stderr); // one write: the processes of an instance share stderr
    }
}

void linux_syscall_stats_note(KernelTask *task, GuestMachine machine, uint64_t number, int64_t ns) {
    int64_t period = linux_syscall_stats_period();
    if (!period) return;
    KernelSyscallStats *s = task->syscall_stats;
    int64_t now = kernel_clock_monotonic_ns();
    int32_t pid = task->process ? task->process->pid : 0;
    if (!s) {
        if (!(s = task->syscall_stats = calloc(1, sizeof(*s)))) return;
        s->pid = pid;
        s->since = now;
    } else if (s->pid != pid) {
        // A fork child inherits the parent's struct; start fresh for the child process.
        memset(s, 0, sizeof(*s));
        s->pid = pid;
        s->since = now;
    }
    unsigned slot = number < STATS_CALLS ? (unsigned)number : STATS_CALLS - 1;
    s->machine = machine;
    ++s->calls[slot];
    s->ns[slot] += ns > 0 ? (uint64_t)ns : 0;
    if (ns > 0 && (uint64_t)ns > s->max_ns[slot]) s->max_ns[slot] = (uint64_t)ns;
    ++s->total;
    if (now - s->since < period) return;
    stats_print(task, machine, s, now);
    memset(s, 0, sizeof(*s));
    s->pid = pid;
    s->since = now;
}

int64_t linux_syscall_stats_mm_wait_begin(const KernelTask *task) {
    return task && task->syscall_stats ? kernel_clock_monotonic_ns() : -1;
}

void linux_syscall_stats_mm_wait_end(KernelTask *task, int64_t began) {
    KernelSyscallStats *s = task ? task->syscall_stats : NULL;
    int32_t pid = task && task->process ? task->process->pid : 0;
    int64_t ns = kernel_clock_monotonic_ns() - began;
    if (!s || s->pid != pid || ns < 1000) return;
    ++s->mm_waits;
    s->mm_wait_ns += (uint64_t)ns;
}

void linux_syscall_stats_release(KernelTask *task) {
    KernelSyscallStats *s = task->syscall_stats;
    if (s && s->total) stats_print(task, s->machine, s, kernel_clock_monotonic_ns()); // what is left
    free(task->syscall_stats);
    task->syscall_stats = NULL;
}

unsigned linux_trace_parse(const char *setting) {
    // Bare "1" is preserved for legacy worker.trace format; categorized names enable [trace:<cat>].
    if (!setting || !*setting || !strcmp(setting, "0") || !strcmp(setting, "1")) return 0;
    if (!strcmp(setting, "all") || !strcmp(setting, "*"))
        return TRACE_CAT_ALL;
    unsigned mask = 0;
    const char *p = setting;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == ':') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != ':') ++p;
        size_t len = (size_t)(p - start);
        if (len == 3 && !memcmp(start, "all", 3)) mask |= TRACE_CAT_ALL;
        else if (len == 3 && !memcmp(start, "sys", 3)) mask |= TRACE_CAT_SYS;
        else if (len == 2 && !memcmp(start, "fs", 2)) mask |= TRACE_CAT_FS;
        else if (len == 3 && !memcmp(start, "net", 3)) mask |= TRACE_CAT_NET;
        else if (len == 3 && !memcmp(start, "mem", 3)) mask |= TRACE_CAT_MEM;
        else if (len == 4 && !memcmp(start, "proc", 4)) mask |= TRACE_CAT_PROC;
        else if (len == 3 && !memcmp(start, "sig", 3)) mask |= TRACE_CAT_SIG;
        else if (len == 4 && !memcmp(start, "sync", 4)) mask |= TRACE_CAT_SYNC;
        else if (len == 6 && !memcmp(start, "binder", 6)) mask |= TRACE_CAT_BINDER;
    }
    return mask;
}

void linux_trace_set_mask(unsigned mask) {
    atomic_store_explicit(&trace_active_mask, mask, memory_order_relaxed);
}

// No trace until the worker sets one (--trace): the runtime reads no environment variable.
unsigned linux_trace_mask(void) {
    return atomic_load_explicit(&trace_active_mask, memory_order_relaxed);
}

static const char *trace_cat_tag(unsigned cat) {
    if (cat & TRACE_CAT_FS)   return "fs";
    if (cat & TRACE_CAT_NET)  return "net";
    if (cat & TRACE_CAT_MEM)  return "mem";
    if (cat & TRACE_CAT_PROC) return "proc";
    if (cat & TRACE_CAT_SIG)  return "sig";
    if (cat & TRACE_CAT_SYNC) return "sync";
    return "sys";
}

const char *linux_syscall_name(GuestMachine machine, uint64_t number, unsigned *category) {
    if (kernel_compat_machine(machine)) { // a 32-bit ABI's name, in the category of the native call it is
        const char *name = kernel_compat_syscall_name(machine, number);
        linux_syscall_name(kernel_compat_native_machine(machine), kernel_compat_native_number(machine, number), category);
        return name ? name : "unknown";
    }
    unsigned cat = TRACE_CAT_SYS;
    const char *name = "unknown";
    if (machine == GUEST_AARCH64) {
        switch (number) {
        case 17:  name = "getcwd"; cat = TRACE_CAT_FS; break;
        case 19:  name = "eventfd2"; cat = TRACE_CAT_SYNC; break;
        case 20:  name = "epoll_create1"; cat = TRACE_CAT_SYNC; break;
        case 21:  name = "epoll_ctl"; cat = TRACE_CAT_SYNC; break;
        case 22:  name = "epoll_pwait"; cat = TRACE_CAT_SYNC; break;
        case 23:  name = "dup"; cat = TRACE_CAT_FS; break;
        case 24:  name = "dup3"; cat = TRACE_CAT_FS; break;
        case 25:  name = "fcntl"; cat = TRACE_CAT_FS; break;
        case 29:  name = "ioctl"; cat = TRACE_CAT_FS; break;
        case 32:  name = "flock"; cat = TRACE_CAT_FS; break;
        case 34:  name = "mkdirat"; cat = TRACE_CAT_FS; break;
        case 35:  name = "unlinkat"; cat = TRACE_CAT_FS; break;
        case 36:  name = "symlinkat"; cat = TRACE_CAT_FS; break;
        case 37:  name = "linkat"; cat = TRACE_CAT_FS; break;
        case 38:  name = "renameat"; cat = TRACE_CAT_FS; break;
        case 43:  name = "statfs"; cat = TRACE_CAT_FS; break;
        case 44:  name = "fstatfs"; cat = TRACE_CAT_FS; break;
        case 45:  name = "truncate"; cat = TRACE_CAT_FS; break;
        case 46:  name = "ftruncate"; cat = TRACE_CAT_FS; break;
        case 48:  name = "faccessat"; cat = TRACE_CAT_FS; break;
        case 49:  name = "chdir"; cat = TRACE_CAT_FS; break;
        case 50:  name = "fchdir"; cat = TRACE_CAT_FS; break;
        case 52:  name = "fchmod"; cat = TRACE_CAT_FS; break;
        case 53:  name = "fchmodat"; cat = TRACE_CAT_FS; break;
        case 54:  name = "fchownat"; cat = TRACE_CAT_FS; break;
        case 55:  name = "fchown"; cat = TRACE_CAT_FS; break;
        case 56:  name = "openat"; cat = TRACE_CAT_FS; break;
        case 57:  name = "close"; cat = TRACE_CAT_FS; break;
        case 59:  name = "pipe2"; cat = TRACE_CAT_FS; break;
        case 61:  name = "getdents64"; cat = TRACE_CAT_FS; break;
        case 62:  name = "lseek"; cat = TRACE_CAT_FS; break;
        case 63:  name = "read"; cat = TRACE_CAT_FS; break;
        case 64:  name = "write"; cat = TRACE_CAT_FS; break;
        case 65:  name = "readv"; cat = TRACE_CAT_FS; break;
        case 66:  name = "writev"; cat = TRACE_CAT_FS; break;
        case 67:  name = "pread64"; cat = TRACE_CAT_FS; break;
        case 68:  name = "pwrite64"; cat = TRACE_CAT_FS; break;
        case 69:  name = "preadv"; cat = TRACE_CAT_FS; break;
        case 70:  name = "pwritev"; cat = TRACE_CAT_FS; break;
        case 72:  name = "pselect6"; cat = TRACE_CAT_SYNC; break;
        case 73:  name = "ppoll"; cat = TRACE_CAT_SYNC; break;
        case 78:  name = "readlinkat"; cat = TRACE_CAT_FS; break;
        case 79:  name = "newfstatat"; cat = TRACE_CAT_FS; break;
        case 80:  name = "fstat"; cat = TRACE_CAT_FS; break;
        case 82:  name = "fsync"; cat = TRACE_CAT_FS; break;
        case 83:  name = "fdatasync"; cat = TRACE_CAT_FS; break;
        case 85:  name = "timerfd_create"; cat = TRACE_CAT_SYNC; break;
        case 86:  name = "timerfd_settime"; cat = TRACE_CAT_SYNC; break;
        case 87:  name = "timerfd_gettime"; cat = TRACE_CAT_SYNC; break;
        case 88:  name = "utimensat"; cat = TRACE_CAT_FS; break;
        case 93:  name = "exit"; cat = TRACE_CAT_PROC; break;
        case 94:  name = "exit_group"; cat = TRACE_CAT_PROC; break;
        case 96:  name = "set_tid_address"; cat = TRACE_CAT_PROC; break;
        case 98:  name = "futex"; cat = TRACE_CAT_SYNC; break;
        case 101: name = "nanosleep"; cat = TRACE_CAT_SYNC; break;
        case 102: name = "getitimer"; cat = TRACE_CAT_SYNC; break;
        case 103: name = "setitimer"; cat = TRACE_CAT_SYNC; break;
        case 107: name = "timer_create"; cat = TRACE_CAT_SYNC; break;
        case 108: name = "timer_gettime"; cat = TRACE_CAT_SYNC; break;
        case 109: name = "timer_getoverrun"; cat = TRACE_CAT_SYNC; break;
        case 110: name = "timer_settime"; cat = TRACE_CAT_SYNC; break;
        case 111: name = "timer_delete"; cat = TRACE_CAT_SYNC; break;
        case 113: name = "clock_gettime"; cat = TRACE_CAT_SYS; break;
        case 114: name = "clock_getres"; cat = TRACE_CAT_SYS; break;
        case 115: name = "clock_nanosleep"; cat = TRACE_CAT_SYNC; break;
        case 124: name = "sched_yield"; cat = TRACE_CAT_PROC; break;
        case 134: name = "rt_sigaction"; cat = TRACE_CAT_SIG; break;
        case 135: name = "rt_sigprocmask"; cat = TRACE_CAT_SIG; break;
        case 154: name = "setpgid"; cat = TRACE_CAT_PROC; break;
        case 155: name = "getpgid"; cat = TRACE_CAT_PROC; break;
        case 156: name = "getsid"; cat = TRACE_CAT_PROC; break;
        case 157: name = "setsid"; cat = TRACE_CAT_PROC; break;
        case 160: name = "uname"; cat = TRACE_CAT_SYS; break;
        case 92:  name = "personality"; cat = TRACE_CAT_PROC; break;
        case 163: name = "getrlimit"; cat = TRACE_CAT_PROC; break;
        case 166: name = "umask"; cat = TRACE_CAT_FS; break;
        case 167: name = "prctl"; cat = TRACE_CAT_PROC; break;
        case 169: name = "gettimeofday"; cat = TRACE_CAT_SYS; break;
        case 172: name = "getpid"; cat = TRACE_CAT_PROC; break;
        case 173: name = "getppid"; cat = TRACE_CAT_PROC; break;
        case 174: name = "getuid"; cat = TRACE_CAT_PROC; break;
        case 175: name = "geteuid"; cat = TRACE_CAT_PROC; break;
        case 176: name = "getgid"; cat = TRACE_CAT_PROC; break;
        case 177: name = "getegid"; cat = TRACE_CAT_PROC; break;
        case 178: name = "gettid"; cat = TRACE_CAT_PROC; break;
        case 198: name = "socket"; cat = TRACE_CAT_NET; break;
        case 199: name = "socketpair"; cat = TRACE_CAT_NET; break;
        case 200: name = "bind"; cat = TRACE_CAT_NET; break;
        case 201: name = "listen"; cat = TRACE_CAT_NET; break;
        case 202: name = "accept"; cat = TRACE_CAT_NET; break;
        case 203: name = "connect"; cat = TRACE_CAT_NET; break;
        case 204: name = "getsockname"; cat = TRACE_CAT_NET; break;
        case 205: name = "getpeername"; cat = TRACE_CAT_NET; break;
        case 206: name = "sendto"; cat = TRACE_CAT_NET; break;
        case 207: name = "recvfrom"; cat = TRACE_CAT_NET; break;
        case 208: name = "setsockopt"; cat = TRACE_CAT_NET; break;
        case 209: name = "getsockopt"; cat = TRACE_CAT_NET; break;
        case 210: name = "shutdown"; cat = TRACE_CAT_NET; break;
        case 211: name = "sendmsg"; cat = TRACE_CAT_NET; break;
        case 212: name = "recvmsg"; cat = TRACE_CAT_NET; break;
        case 214: name = "brk"; cat = TRACE_CAT_MEM; break;
        case 215: name = "munmap"; cat = TRACE_CAT_MEM; break;
        case 216: name = "mremap"; cat = TRACE_CAT_MEM; break;
        case 220: name = "clone"; cat = TRACE_CAT_PROC; break;
        case 221: name = "execve"; cat = TRACE_CAT_PROC; break;
        case 222: name = "mmap"; cat = TRACE_CAT_MEM; break;
        case 226: name = "mprotect"; cat = TRACE_CAT_MEM; break;
        case 233: name = "madvise"; cat = TRACE_CAT_MEM; break;
        case 242: name = "accept4"; cat = TRACE_CAT_NET; break;
        case 260: name = "wait4"; cat = TRACE_CAT_PROC; break;
        case 261: name = "prlimit64"; cat = TRACE_CAT_PROC; break;
        case 276: name = "renameat2"; cat = TRACE_CAT_FS; break;
        case 277: name = "seccomp"; cat = TRACE_CAT_PROC; break;
        case 278: name = "getrandom"; cat = TRACE_CAT_SYS; break;
        case 279: name = "memfd_create"; cat = TRACE_CAT_MEM; break;
        case 286: name = "preadv2"; cat = TRACE_CAT_FS; break;
        case 287: name = "pwritev2"; cat = TRACE_CAT_FS; break;
        case 283: name = "membarrier"; cat = TRACE_CAT_SYNC; break;
        case 291: name = "statx"; cat = TRACE_CAT_FS; break;
        case 293: name = "rseq"; cat = TRACE_CAT_PROC; break;
        case 425: name = "io_uring_setup"; cat = TRACE_CAT_SYNC; break;
        case 424: name = "pidfd_send_signal"; cat = TRACE_CAT_SIG; break;
        case 434: name = "pidfd_open"; cat = TRACE_CAT_PROC; break;
        case 435: name = "clone3"; cat = TRACE_CAT_PROC; break;
        case 436: name = "close_range"; cat = TRACE_CAT_FS; break;
        case 437: name = "openat2"; cat = TRACE_CAT_FS; break;
        case 439: name = "faccessat2"; cat = TRACE_CAT_FS; break;
        case 441: name = "epoll_pwait2"; cat = TRACE_CAT_SYNC; break;
        case 452: name = "fchmodat2"; cat = TRACE_CAT_FS; break;
        default: break;
        }
    } else {
        switch (number) {
        case 0:   name = "read"; cat = TRACE_CAT_FS; break;
        case 1:   name = "write"; cat = TRACE_CAT_FS; break;
        case 2:   name = "open"; cat = TRACE_CAT_FS; break;
        case 3:   name = "close"; cat = TRACE_CAT_FS; break;
        case 4:   name = "stat"; cat = TRACE_CAT_FS; break;
        case 5:   name = "fstat"; cat = TRACE_CAT_FS; break;
        case 6:   name = "lstat"; cat = TRACE_CAT_FS; break;
        case 7:   name = "poll"; cat = TRACE_CAT_SYNC; break;
        case 8:   name = "lseek"; cat = TRACE_CAT_FS; break;
        case 9:   name = "mmap"; cat = TRACE_CAT_MEM; break;
        case 10:  name = "mprotect"; cat = TRACE_CAT_MEM; break;
        case 11:  name = "munmap"; cat = TRACE_CAT_MEM; break;
        case 12:  name = "brk"; cat = TRACE_CAT_MEM; break;
        case 13:  name = "rt_sigaction"; cat = TRACE_CAT_SIG; break;
        case 14:  name = "rt_sigprocmask"; cat = TRACE_CAT_SIG; break;
        case 16:  name = "ioctl"; cat = TRACE_CAT_FS; break;
        case 17:  name = "pread64"; cat = TRACE_CAT_FS; break;
        case 18:  name = "pwrite64"; cat = TRACE_CAT_FS; break;
        case 19:  name = "readv"; cat = TRACE_CAT_FS; break;
        case 20:  name = "writev"; cat = TRACE_CAT_FS; break;
        case 21:  name = "access"; cat = TRACE_CAT_FS; break;
        case 22:  name = "pipe"; cat = TRACE_CAT_FS; break;
        case 23:  name = "select"; cat = TRACE_CAT_SYNC; break;
        case 24:  name = "sched_yield"; cat = TRACE_CAT_PROC; break;
        case 25:  name = "mremap"; cat = TRACE_CAT_MEM; break;
        case 28:  name = "madvise"; cat = TRACE_CAT_MEM; break;
        case 32:  name = "dup"; cat = TRACE_CAT_FS; break;
        case 33:  name = "dup2"; cat = TRACE_CAT_FS; break;
        case 35:  name = "nanosleep"; cat = TRACE_CAT_SYNC; break;
        case 36:  name = "getitimer"; cat = TRACE_CAT_SYNC; break;
        case 37:  name = "alarm"; cat = TRACE_CAT_SYNC; break;
        case 38:  name = "setitimer"; cat = TRACE_CAT_SYNC; break;
        case 222: name = "timer_create"; cat = TRACE_CAT_SYNC; break;
        case 223: name = "timer_settime"; cat = TRACE_CAT_SYNC; break;
        case 224: name = "timer_gettime"; cat = TRACE_CAT_SYNC; break;
        case 225: name = "timer_getoverrun"; cat = TRACE_CAT_SYNC; break;
        case 226: name = "timer_delete"; cat = TRACE_CAT_SYNC; break;
        case 39:  name = "getpid"; cat = TRACE_CAT_PROC; break;
        case 41:  name = "socket"; cat = TRACE_CAT_NET; break;
        case 42:  name = "connect"; cat = TRACE_CAT_NET; break;
        case 43:  name = "accept"; cat = TRACE_CAT_NET; break;
        case 44:  name = "sendto"; cat = TRACE_CAT_NET; break;
        case 45:  name = "recvfrom"; cat = TRACE_CAT_NET; break;
        case 46:  name = "sendmsg"; cat = TRACE_CAT_NET; break;
        case 47:  name = "recvmsg"; cat = TRACE_CAT_NET; break;
        case 48:  name = "shutdown"; cat = TRACE_CAT_NET; break;
        case 49:  name = "bind"; cat = TRACE_CAT_NET; break;
        case 50:  name = "listen"; cat = TRACE_CAT_NET; break;
        case 51:  name = "getsockname"; cat = TRACE_CAT_NET; break;
        case 52:  name = "getpeername"; cat = TRACE_CAT_NET; break;
        case 53:  name = "socketpair"; cat = TRACE_CAT_NET; break;
        case 54:  name = "setsockopt"; cat = TRACE_CAT_NET; break;
        case 55:  name = "getsockopt"; cat = TRACE_CAT_NET; break;
        case 56:  name = "clone"; cat = TRACE_CAT_PROC; break;
        case 59:  name = "execve"; cat = TRACE_CAT_PROC; break;
        case 60:  name = "exit"; cat = TRACE_CAT_PROC; break;
        case 61:  name = "wait4"; cat = TRACE_CAT_PROC; break;
        case 62:  name = "kill"; cat = TRACE_CAT_SIG; break;
        case 63:  name = "uname"; cat = TRACE_CAT_SYS; break;
        case 135: name = "personality"; cat = TRACE_CAT_PROC; break;
        case 72:  name = "fcntl"; cat = TRACE_CAT_FS; break;
        case 73:  name = "flock"; cat = TRACE_CAT_FS; break;
        case 74:  name = "fsync"; cat = TRACE_CAT_FS; break;
        case 75:  name = "fdatasync"; cat = TRACE_CAT_FS; break;
        case 76:  name = "truncate"; cat = TRACE_CAT_FS; break;
        case 77:  name = "ftruncate"; cat = TRACE_CAT_FS; break;
        case 78:  name = "getdents"; cat = TRACE_CAT_FS; break;
        case 79:  name = "getcwd"; cat = TRACE_CAT_FS; break;
        case 80:  name = "chdir"; cat = TRACE_CAT_FS; break;
        case 81:  name = "fchdir"; cat = TRACE_CAT_FS; break;
        case 82:  name = "rename"; cat = TRACE_CAT_FS; break;
        case 83:  name = "mkdir"; cat = TRACE_CAT_FS; break;
        case 84:  name = "rmdir"; cat = TRACE_CAT_FS; break;
        case 86:  name = "link"; cat = TRACE_CAT_FS; break;
        case 87:  name = "unlink"; cat = TRACE_CAT_FS; break;
        case 88:  name = "symlink"; cat = TRACE_CAT_FS; break;
        case 89:  name = "readlink"; cat = TRACE_CAT_FS; break;
        case 91:  name = "fchmod"; cat = TRACE_CAT_FS; break;
        case 92:  name = "chown"; cat = TRACE_CAT_FS; break;
        case 93:  name = "fchown"; cat = TRACE_CAT_FS; break;
        case 94:  name = "lchown"; cat = TRACE_CAT_FS; break;
        case 95:  name = "umask"; cat = TRACE_CAT_FS; break;
        case 96:  name = "gettimeofday"; cat = TRACE_CAT_SYS; break;
        case 97:  name = "getrlimit"; cat = TRACE_CAT_PROC; break;
        case 98:  name = "getrusage"; cat = TRACE_CAT_PROC; break;
        case 99:  name = "sysinfo"; cat = TRACE_CAT_SYS; break;
        case 275: name = "splice"; cat = TRACE_CAT_FS; break;
        case 276: name = "tee"; cat = TRACE_CAT_FS; break;
        case 101: name = "ptrace"; cat = TRACE_CAT_PROC; break;
        case 102: name = "getuid"; cat = TRACE_CAT_PROC; break;
        case 104: name = "getgid"; cat = TRACE_CAT_PROC; break;
        case 105: name = "setuid"; cat = TRACE_CAT_PROC; break;
        case 106: name = "setgid"; cat = TRACE_CAT_PROC; break;
        case 107: name = "geteuid"; cat = TRACE_CAT_PROC; break;
        case 108: name = "getegid"; cat = TRACE_CAT_PROC; break;
        case 109: name = "setpgid"; cat = TRACE_CAT_PROC; break;
        case 110: name = "getppid"; cat = TRACE_CAT_PROC; break;
        case 111: name = "getpgrp"; cat = TRACE_CAT_PROC; break;
        case 112: name = "setsid"; cat = TRACE_CAT_PROC; break;
        case 121: name = "getpgid"; cat = TRACE_CAT_PROC; break;
        case 124: name = "getsid"; cat = TRACE_CAT_PROC; break;
        case 137: name = "statfs"; cat = TRACE_CAT_FS; break;
        case 138: name = "fstatfs"; cat = TRACE_CAT_FS; break;
        case 157: name = "prctl"; cat = TRACE_CAT_PROC; break;
        case 158: name = "arch_prctl"; cat = TRACE_CAT_PROC; break;
        case 154: name = "modify_ldt"; cat = TRACE_CAT_MEM; break;
        case 186: name = "gettid"; cat = TRACE_CAT_PROC; break;
        case 132: name = "utime"; cat = TRACE_CAT_FS; break;
        case 201: name = "time"; cat = TRACE_CAT_SYS; break;
        case 200: name = "tkill"; cat = TRACE_CAT_SIG; break;
        case 202: name = "futex"; cat = TRACE_CAT_SYNC; break;
        case 213: name = "epoll_create"; cat = TRACE_CAT_SYNC; break;
        case 217: name = "getdents64"; cat = TRACE_CAT_FS; break;
        case 218: name = "set_tid_address"; cat = TRACE_CAT_PROC; break;
        case 228: name = "clock_gettime"; cat = TRACE_CAT_SYS; break;
        case 229: name = "clock_getres"; cat = TRACE_CAT_SYS; break;
        case 230: name = "clock_nanosleep"; cat = TRACE_CAT_SYNC; break;
        case 231: name = "exit_group"; cat = TRACE_CAT_PROC; break;
        case 234: name = "tgkill"; cat = TRACE_CAT_SIG; break;
        case 232: name = "epoll_wait"; cat = TRACE_CAT_SYNC; break;
        case 233: name = "epoll_ctl"; cat = TRACE_CAT_SYNC; break;
        case 235: name = "utimes"; cat = TRACE_CAT_FS; break;
        case 257: name = "openat"; cat = TRACE_CAT_FS; break;
        case 258: name = "mkdirat"; cat = TRACE_CAT_FS; break;
        case 260: name = "fchownat"; cat = TRACE_CAT_FS; break;
        case 261: name = "futimesat"; cat = TRACE_CAT_FS; break;
        case 262: name = "newfstatat"; cat = TRACE_CAT_FS; break;
        case 263: name = "unlinkat"; cat = TRACE_CAT_FS; break;
        case 264: name = "renameat"; cat = TRACE_CAT_FS; break;
        case 265: name = "linkat"; cat = TRACE_CAT_FS; break;
        case 266: name = "symlinkat"; cat = TRACE_CAT_FS; break;
        case 267: name = "readlinkat"; cat = TRACE_CAT_FS; break;
        case 268: name = "fchmodat"; cat = TRACE_CAT_FS; break;
        case 269: name = "faccessat"; cat = TRACE_CAT_FS; break;
        case 270: name = "pselect6"; cat = TRACE_CAT_SYNC; break;
        case 271: name = "ppoll"; cat = TRACE_CAT_SYNC; break;
        case 273: name = "set_robust_list"; cat = TRACE_CAT_SYNC; break;
        case 274: name = "get_robust_list"; cat = TRACE_CAT_SYNC; break;
        case 280: name = "utimensat"; cat = TRACE_CAT_FS; break;
        case 281: name = "epoll_pwait"; cat = TRACE_CAT_SYNC; break;
        case 283: name = "timerfd_create"; cat = TRACE_CAT_SYNC; break;
        case 284: name = "eventfd"; cat = TRACE_CAT_SYNC; break;
        case 286: name = "timerfd_settime"; cat = TRACE_CAT_SYNC; break;
        case 287: name = "timerfd_gettime"; cat = TRACE_CAT_SYNC; break;
        case 288: name = "accept4"; cat = TRACE_CAT_NET; break;
        case 290: name = "eventfd2"; cat = TRACE_CAT_SYNC; break;
        case 291: name = "epoll_create1"; cat = TRACE_CAT_SYNC; break;
        case 292: name = "dup3"; cat = TRACE_CAT_FS; break;
        case 293: name = "pipe2"; cat = TRACE_CAT_FS; break;
        case 302: name = "prlimit64"; cat = TRACE_CAT_PROC; break;
        case 316: name = "renameat2"; cat = TRACE_CAT_FS; break;
        case 317: name = "seccomp"; cat = TRACE_CAT_PROC; break;
        case 318: name = "getrandom"; cat = TRACE_CAT_SYS; break;
        case 319: name = "memfd_create"; cat = TRACE_CAT_MEM; break;
        case 295: name = "preadv"; cat = TRACE_CAT_FS; break;
        case 296: name = "pwritev"; cat = TRACE_CAT_FS; break;
        case 327: name = "preadv2"; cat = TRACE_CAT_FS; break;
        case 328: name = "pwritev2"; cat = TRACE_CAT_FS; break;
        case 324: name = "membarrier"; cat = TRACE_CAT_SYNC; break;
        case 332: name = "statx"; cat = TRACE_CAT_FS; break;
        case 334: name = "rseq"; cat = TRACE_CAT_PROC; break;
        case 425: name = "io_uring_setup"; cat = TRACE_CAT_SYNC; break;
        case 424: name = "pidfd_send_signal"; cat = TRACE_CAT_SIG; break;
        case 434: name = "pidfd_open"; cat = TRACE_CAT_PROC; break;
        case 435: name = "clone3"; cat = TRACE_CAT_PROC; break;
        case 436: name = "close_range"; cat = TRACE_CAT_FS; break;
        case 437: name = "openat2"; cat = TRACE_CAT_FS; break;
        case 439: name = "faccessat2"; cat = TRACE_CAT_FS; break;
        case 441: name = "epoll_pwait2"; cat = TRACE_CAT_SYNC; break;
        case 452: name = "fchmodat2"; cat = TRACE_CAT_FS; break;
        default: break;
        }
    }
    if (category) *category = cat;
    return name;
}

const char *record_syscall_name(unsigned abi, int number) {
    return linux_syscall_name(abi == REC_LINUX_ARM ? GUEST_AARCH64 : GUEST_X86_64, (uint32_t)number, NULL);
}

GuestSyscallResult linux_trace_syscall(GuestMachine machine, const GuestSyscall *call, GuestSyscallResult res) {
    unsigned mask = linux_trace_mask();
    if (mask) {
        unsigned cat = TRACE_CAT_SYS;
        const char *name = linux_syscall_name(machine, call->number, &cat);
        if (mask & cat) {
            // The calling thread's guest id, as strace -f shows it: an instance's processes and
            // threads write to the same stream.
            // One write of a line of its own: a stream that formats in place is not theirs to share.
            char line[256];
            snprintf(line, sizeof line, "[trace:%s %d] %s(#%llu)(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld\n",
                    trace_cat_tag(cat), kernel_current ? (int)kernel_current->tid : 0, name,
                    (unsigned long long)call->number,
                    (unsigned long long)call->args[0], (unsigned long long)call->args[1],
                    (unsigned long long)call->args[2], (unsigned long long)call->args[3],
                    (unsigned long long)call->args[4], (unsigned long long)call->args[5],
                    (long long)res.value);
            fputs(line, stderr);
        }
    }
    return res;
}
