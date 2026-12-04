#include "guest.h"
#include "abi_wire.h"
#include "clock.h"
#include "errno_map.h"
#include "futex.h"
#include "instance.h"
#include "fs/kernfs.h"
#include "net/identity.h"
#include "sys_cred.h"
#include "sys_file.h"
#include "sys_process.h"
#include "sys_task.h"
#include "sys_signal.h"
#include "signalfd.h"
#include "syscall_table.h"
#include "vfork.h"
#include "task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_F_DUPFD = 0,
    LINUX_F_GETFD = 1,
    LINUX_F_SETFD = 2,
    LINUX_F_GETFL = 3,
    LINUX_F_SETFL = 4,
    LINUX_F_DUPFD_CLOEXEC = 1030,
};

static _Atomic int trace_initialized;
static _Atomic unsigned trace_active_mask;

unsigned linux_trace_parse_env(const char *env_value) {
    // Bare "1" is preserved for legacy worker.trace format; categorized names enable [trace:<cat>].
    if (!env_value || !*env_value || !strcmp(env_value, "0") || !strcmp(env_value, "1")) return 0;
    if (!strcmp(env_value, "all") || !strcmp(env_value, "*"))
        return TRACE_CAT_ALL;
    unsigned mask = 0;
    const char *p = env_value;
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
    }
    return mask;
}

void linux_trace_set_mask(unsigned mask) {
    atomic_store_explicit(&trace_active_mask, mask, memory_order_relaxed);
    atomic_store_explicit(&trace_initialized, 1, memory_order_release);
}

unsigned linux_trace_mask(void) {
    if (!atomic_load_explicit(&trace_initialized, memory_order_acquire)) {
        unsigned m = linux_trace_parse_env(getenv("ELFRUN_TRACE"));
        atomic_store_explicit(&trace_active_mask, m, memory_order_relaxed);
        atomic_store_explicit(&trace_initialized, 1, memory_order_release);
    }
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
        case 163: name = "getrlimit"; cat = TRACE_CAT_PROC; break;
        case 166: name = "umask"; cat = TRACE_CAT_FS; break;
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
        case 278: name = "getrandom"; cat = TRACE_CAT_SYS; break;
        case 279: name = "memfd_create"; cat = TRACE_CAT_MEM; break;
        case 286: name = "preadv2"; cat = TRACE_CAT_FS; break;
        case 287: name = "pwritev2"; cat = TRACE_CAT_FS; break;
        case 283: name = "membarrier"; cat = TRACE_CAT_SYNC; break;
        case 291: name = "statx"; cat = TRACE_CAT_FS; break;
        case 293: name = "rseq"; cat = TRACE_CAT_PROC; break;
        case 425: name = "io_uring_setup"; cat = TRACE_CAT_SYNC; break;
        case 435: name = "clone3"; cat = TRACE_CAT_PROC; break;
        case 437: name = "openat2"; cat = TRACE_CAT_FS; break;
        case 439: name = "faccessat2"; cat = TRACE_CAT_FS; break;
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
        case 63:  name = "uname"; cat = TRACE_CAT_SYS; break;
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
        case 158: name = "arch_prctl"; cat = TRACE_CAT_PROC; break;
        case 186: name = "gettid"; cat = TRACE_CAT_PROC; break;
        case 132: name = "utime"; cat = TRACE_CAT_FS; break;
        case 201: name = "time"; cat = TRACE_CAT_SYS; break;
        case 202: name = "futex"; cat = TRACE_CAT_SYNC; break;
        case 213: name = "epoll_create"; cat = TRACE_CAT_SYNC; break;
        case 217: name = "getdents64"; cat = TRACE_CAT_FS; break;
        case 218: name = "set_tid_address"; cat = TRACE_CAT_PROC; break;
        case 228: name = "clock_gettime"; cat = TRACE_CAT_SYS; break;
        case 229: name = "clock_getres"; cat = TRACE_CAT_SYS; break;
        case 230: name = "clock_nanosleep"; cat = TRACE_CAT_SYNC; break;
        case 231: name = "exit_group"; cat = TRACE_CAT_PROC; break;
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
        case 435: name = "clone3"; cat = TRACE_CAT_PROC; break;
        case 437: name = "openat2"; cat = TRACE_CAT_FS; break;
        case 439: name = "faccessat2"; cat = TRACE_CAT_FS; break;
        case 452: name = "fchmodat2"; cat = TRACE_CAT_FS; break;
        default: break;
        }
    }
    if (category) *category = cat;
    return name;
}

static GuestSyscallResult trace_return(GuestMachine machine, const GuestSyscall *call, GuestSyscallResult res) {
    unsigned mask = linux_trace_mask();
    if (mask) {
        unsigned cat = TRACE_CAT_SYS;
        const char *name = linux_syscall_name(machine, call->number, &cat);
        if (mask & cat) {
            fprintf(stderr, "[trace:%s] %s(#%llu)(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld\n",
                    trace_cat_tag(cat), name, (unsigned long long)call->number,
                    (unsigned long long)call->args[0], (unsigned long long)call->args[1],
                    (unsigned long long)call->args[2], (unsigned long long)call->args[3],
                    (unsigned long long)call->args[4], (unsigned long long)call->args[5],
                    (long long)res.value);
        }
    }
    return res;
}

static int measure_strings(size_t *remaining, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        if (length > *remaining) return -1;
        *remaining -= length;
    }
    return 0;
}

static void put_strings(GuestRegion stack, unsigned char *storage, size_t *cursor,
                        uint64_t **words, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        memcpy(storage + *cursor, strings[index], length);
        *(*words)++ = stack.start.value + *cursor;
        *cursor += length;
    }
    *(*words)++ = 0;
}

int guest_initial_stack(const ElfImage *image, GuestRegion stack, unsigned char *storage,
                        size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp) {
    // argc, argv, envp, and Linux auxv. Strings live above the aligned table.
    enum { AUX_WORDS = 26, AT_PLATFORM = 15, AT_HWCAP = 16, AT_HWCAP2 = 26, AT_SYSINFO_EHDR = 33, AT_MINSIGSTKSZ = 51 };
    const char *platform = cpu && cpu->platform ? cpu->platform : NULL;
    size_t fixed_words = 3 + AUX_WORDS + 2 + (vdso.value ? 2 : 0) + (cpu ? 4 : 0) + (platform ? 2 : 0) +
                         (cpu && cpu->minsigstksz ? 2 : 0);
    size_t max_words = stack.size / sizeof(uint64_t);
    if (!argc || stack.size < 16 || argc > max_words || envc > max_words - argc ||
        max_words - argc - envc < fixed_words)
        return -1;
    size_t words_size = (argc + envc + fixed_words) * sizeof(uint64_t);
    size_t random_start = (size_t)stack.size - 16;
    size_t execfn_size = strlen(execfn) + 1;
    size_t platform_size = platform ? strlen(platform) + 1 : 0;
    if (execfn_size + platform_size > random_start) return -1;
    size_t execfn_start = random_start - execfn_size;
    size_t platform_start = execfn_start - platform_size;
    size_t args_start = platform_start;
    if (measure_strings(&args_start, argc, argv) || measure_strings(&args_start, envc, envp) ||
        words_size > args_start)
        return -1;
    size_t table_start = (args_start - words_size) & ~(size_t)15;
    uint64_t *words = (uint64_t *)(storage + table_start);
    *words++ = argc;
    size_t cursor = args_start;
    put_strings(stack, storage, &cursor, &words, argc, argv);
    put_strings(stack, storage, &cursor, &words, envc, envp);
    memcpy(storage + execfn_start, execfn, execfn_size);
    if (platform) memcpy(storage + platform_start, platform, platform_size);
    memcpy(storage + random_start, random, 16);
    const KernelCredentials *cred = kernel_cred_current();
    const uint64_t auxv[] = {
        3, image->phdr.value, 4, image->phentsize, 5, image->phnum, 6, page_size,
        7, interpreter_base.value, 9, image->entry.value,
        11, cred->uid, 12, cred->euid, 13, cred->gid, 14, cred->egid, 23, kernel_current ? kernel_current->secure_exec : 0,
        25, stack.start.value + random_start, 31, stack.start.value + execfn_start,
    };
    _Static_assert(sizeof(auxv) / sizeof(auxv[0]) == AUX_WORDS, "initial auxv size");
    memcpy(words, auxv, sizeof(auxv));
    words += AUX_WORDS;
    if (cpu) {
        *words++ = AT_HWCAP;
        *words++ = cpu->hwcap;
        *words++ = AT_HWCAP2;
        *words++ = cpu->hwcap2;
        if (cpu->minsigstksz) {
            *words++ = AT_MINSIGSTKSZ;
            *words++ = cpu->minsigstksz;
        }
    }
    if (platform) {
        *words++ = AT_PLATFORM;
        *words++ = stack.start.value + platform_start;
    }
    if (vdso.value) {
        *words++ = AT_SYSINFO_EHDR;
        *words++ = vdso.value;
    }
    *words++ = 0;
    *words = 0;
    sp->value = stack.start.value + table_start;
    return 0;
}

int64_t linux_clock_operation(const GuestMemory *memory, GuestOperation op, const uint64_t args[6],
                              int (*sample)(uint32_t clock, int resolution, int64_t value[2])) {
    int timespec = op == GUEST_CLOCK_GETTIME || op == GUEST_CLOCK_GETRES;
    uint32_t clock = timespec ? (uint32_t)args[0] : 0; // CLOCK_REALTIME for time/gettimeofday.
    int64_t value[2];
    int error = sample(clock, op == GUEST_CLOCK_GETRES, value);
    if (error) return error;
    if (op == GUEST_CLOCK_GETTIME && kernel_clock_is_monotonic(clock) && kernel_clock_offset_ns()) {
        // The host sampled its own clock; the guest's runs ahead of it by the offset (core/clock.h).
        int64_t ns = value[0] * 1000000000 + value[1] + kernel_clock_offset_ns();
        value[0] = ns / 1000000000;
        value[1] = ns % 1000000000;
    }
    uint64_t output = timespec ? args[1] : args[0];
    size_t bytes = op == GUEST_TIME ? sizeof(value[0]) : sizeof(value);
    if (op == GUEST_GETTIMEOFDAY) value[1] /= 1000;
    uint64_t zone = op == GUEST_GETTIMEOFDAY ? args[1] : 0;
    const int32_t utc[2] = {0, 0};
    if ((output || op == GUEST_CLOCK_GETTIME) &&
        guest_memory_prefix(memory, (GuestAddress){output}, bytes, GUEST_WRITE) != bytes)
        return -LINUX_EFAULT;
    if (zone && guest_memory_prefix(memory, (GuestAddress){zone}, sizeof(utc), GUEST_WRITE) != sizeof(utc))
        return -LINUX_EFAULT;
    if (output) memcpy(guest_memory_data(memory, output), value, bytes);
    if (zone) memcpy(guest_memory_data(memory, zone), utc, sizeof(utc));
    return op == GUEST_TIME ? value[0] : 0;
}

// An operation of the host, or of core/ for the file operations of a process whose files are on
// the mount table.
static int64_t operate(KernelTask *task, const GuestHost *host, GuestOperation op, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    if (host->kernel_files && kernel_files_handles(op))
        return kernel_files_operation(host->kernel_files, memory, op, args);
    return host->operation ? host->operation(task, op, args) : -LINUX_ENOSYS;
}

// ioctl: the file's, but for the requests of the test-only operation (GUEST_TEST_IOCTL_*) where
// the worker enables it.
static int64_t ioctl_guest(KernelTask *task, const GuestHost *host, const uint64_t args[6]) {
    uint32_t request = (uint32_t)args[1];
    if (request == GUEST_TEST_IOCTL_HOST_HANDLE || request == GUEST_TEST_IOCTL_IMPORT) {
        GuestTestImport import = {0};
        if (request == GUEST_TEST_IOCTL_IMPORT &&
            guest_copy_in(task->process->memory, args[2], &import, sizeof(import)))
            return -LINUX_EFAULT;
        const uint64_t test[6] = {request == GUEST_TEST_IOCTL_IMPORT ? GUEST_TEST_IMPORT : GUEST_TEST_HOST_HANDLE,
                                  args[0], (uint64_t)(int64_t)import.pid, (uint64_t)import.handle};
        int64_t result = host->operation ? host->operation(task, GUEST_TEST_HANDLE, test) : -LINUX_ENOSYS;
        if (result != -LINUX_ENOSYS) return result;
    }
    return operate(task, host, GUEST_IOCTL, args);
}

// setxattr .. fremovexattr, the `index`th of the twelve calls in Linux's order (set, get, list and
// remove, each by path, by path without following a link, and by descriptor). The files of a
// process whose host keeps its own have none.
static int64_t xattr(KernelTask *task, const GuestHost *host, uint64_t index, const uint64_t args[6]) {
    static const GuestOperation operations[] = {GUEST_SETXATTR, GUEST_GETXATTR, GUEST_LISTXATTR, GUEST_REMOVEXATTR};
    if (!host->kernel_files) return -LINUX_EOPNOTSUPP;
    const uint64_t normalized[6] = {args[0], args[1], args[2], args[3], args[4], index % 3};
    return operate(task, host, operations[index / 3], normalized);
}

// setpgid, getpgid, getsid and setsid (`op`, with Linux's arguments): the process table's
// (core/sys_process.h); the host's operation for a process without one.
static int64_t job_control(KernelTask *task, const GuestHost *host, GuestOperation op, const uint64_t args[6]) {
    if (!kernel_process_table(task->process)) return operate(task, host, op, args);
    enum GuestJobOperation operation = op == GUEST_SETPGID ? JOB_SET_GROUP
                                     : op == GUEST_GETPGID ? JOB_GET_GROUP
                                     : op == GUEST_GETSID ? JOB_GET_SESSION : JOB_SET_SESSION;
    return kernel_job_control(task, operation, (int32_t)args[0], (int32_t)args[1]);
}

// getpid, getppid, gettid, wait4 and set_tid_address: the process table's, or the host's operation
// for a process without one.
static int64_t identity(KernelTask *task, const GuestHost *host, GuestOperation op, const uint64_t args[6]) {
    if (!kernel_process_table(task->process)) return operate(task, host, op, args);
    switch (op) {
    case GUEST_GETPID: return kernel_getpid(task);
    case GUEST_GETPPID: return kernel_getppid(task);
    case GUEST_GETTID: return kernel_gettid(task);
    case GUEST_WAIT: return kernel_wait4(task, args);
    case GUEST_SET_TID_ADDRESS: {
        int64_t result = operate(task, host, op, args);
        return result < 0 ? result : kernel_gettid(task);
    }
    default: return -LINUX_ENOSYS;
    }
}

// futex: core/'s, for the PI commands of a process whose PI futexes it keeps (core/sys_process.h);
// the host's operation otherwise.
static int64_t futex_guest(KernelTask *task, const GuestHost *host, const uint64_t args[6]) {
    if (kernel_futex_words(task->process) && kernel_futex_is_pi(args[1])) return kernel_futex_pi_call(task, args);
    return operate(task, host, GUEST_FUTEX, args);
}

// set_robust_list and get_robust_list (`op`): core/'s where it keeps the robust lists, the host's
// operation otherwise.
static int64_t robust_list(KernelTask *task, const GuestHost *host, GuestOperation op, const uint64_t args[6]) {
    if (!kernel_futex_words(task->process)) return operate(task, host, op, args);
    return op == GUEST_SET_ROBUST_LIST ? kernel_set_robust_list(task, args[0], args[1])
                                       : kernel_get_robust_list(task, (int32_t)args[0], args[1], args[2]);
}

static int64_t waitid_guest(KernelTask *task, const uint64_t args[6]) {
    return kernel_process_table(task->process) ? kernel_waitid(task, args) : -LINUX_ENOSYS;
}

// A tid word clone writes: 4 bytes, aligned, writable.
static int tid_word(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) &&
           guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
}

static void store_tid(const GuestMemory *memory, uint64_t address, int64_t tid) {
    __atomic_store_n((uint32_t *)guest_memory_data(memory, address), (uint32_t)tid, __ATOMIC_RELEASE);
}

typedef struct {
    const GuestHost *host;
} CloneHost;

static int64_t create_task(KernelTask *task, int kind, const uint64_t args[6], void *context) {
    const CloneHost *clone = context;
    return operate(task, clone->host, kind == KERNEL_TASK_THREAD ? GUEST_CLONE_THREAD : GUEST_FORK, args);
}

// clone, fork and vfork (sys_task.h). The host creates the task (GUEST_CLONE_THREAD, GUEST_FORK
// with KernelCloneArgs) and core/ writes the tids: the process table's (kernel_clone_task), or,
// without one, the host's. A new thread runs no guest code before this returns in its parent, so
// it finds them written; a new process writes its own CHILD_SETTID.
static int64_t clone_guest(KernelTask *task, const GuestHost *host, KernelCloneArgs request, int kind) {
    const GuestMemory *memory = task->process->memory;
    uint64_t flags = request.flags;
    if ((flags & KERNEL_CLONE_PARENT_SETTID) && !tid_word(memory, request.parent_tid)) return -LINUX_EFAULT;
    if ((flags & (KERNEL_CLONE_CHILD_SETTID | KERNEL_CLONE_CHILD_CLEARTID)) && !tid_word(memory, request.child_tid))
        return -LINUX_EFAULT;
    if (kernel_process_table(task->process)) {
        CloneHost clone = {host};
        return kernel_clone_task(task, &request, kind, create_task, &clone);
    }
    const uint64_t args[6] = {flags, request.stack, request.parent_tid, request.child_tid, request.tls};
    int64_t tid = operate(task, host, kind == KERNEL_TASK_THREAD ? GUEST_CLONE_THREAD : GUEST_FORK, args);
    if (tid < 0) return tid;
    if (tid > 0 && (flags & KERNEL_CLONE_PARENT_SETTID)) store_tid(memory, request.parent_tid, tid);
    if (flags & KERNEL_CLONE_CHILD_SETTID) {
        if (kind == KERNEL_TASK_THREAD) store_tid(memory, request.child_tid, tid);
        else if (tid == 0) store_tid(memory, request.child_tid, identity(task, host, GUEST_GETTID, args));
    }
    return tid;
}

static int64_t clone_syscall(KernelTask *task, const GuestHost *host, GuestMachine machine,
                             const uint64_t args[6]) {
    KernelCloneArgs request;
    int kind = kernel_clone_decode(machine, args, &request);
    return kind < 0 ? kind : clone_guest(task, host, request, kind);
}

static int64_t read_write(KernelTask *task, const GuestHost *host,
                          const GuestSyscall *call, int writing) {
    const GuestMemory *memory = task->process->memory;
    int fd = (int)(uint32_t)call->args[0];
    if (!guest_fd_file(host->files, fd)) return -LINUX_EBADF;
    size_t max_count = (size_t)INT32_MAX & ~(memory->page_size - 1);
    size_t requested = call->args[2] > max_count ? max_count : (size_t)call->args[2];
    GuestAddress address = {call->args[1]};
    size_t count = requested
        ? guest_memory_prefix(memory, address, requested, writing ? GUEST_READ : GUEST_WRITE) : 0;
    if (requested && !count) return -LINUX_EFAULT;
    GuestFileDescription *file = guest_fd_acquire(host->files, fd);
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = host->kernel_files
        ? kernel_files_transfer(host->kernel_files, memory, resource, &(GuestIOVec){address, count}, 1, writing)
        : host->rw(resource, address, count, writing);
    guest_file_release(file);
    return result;
}

static int64_t pread_pwrite(KernelTask *task, const GuestHost *host,
                            const uint64_t args[6], int writing) {
    const GuestMemory *memory = task->process->memory;
    int fd = (int)(uint32_t)args[0];
    if (!guest_fd_file(host->files, fd)) return -LINUX_EBADF;
    if ((int64_t)args[3] < 0) return -LINUX_EINVAL;
    size_t max_count = (size_t)INT32_MAX & ~(memory->page_size - 1);
    size_t requested = args[2] > max_count ? max_count : (size_t)args[2];
    GuestAddress address = {args[1]};
    size_t count = requested
        ? guest_memory_prefix(memory, address, requested, writing ? GUEST_READ : GUEST_WRITE) : 0;
    if (requested && !count) return -LINUX_EFAULT;
    uint64_t norm[6] = {args[0], args[1], (uint64_t)count, args[3], 0, 0};
    return operate(task, host, writing ? GUEST_PWRITE : GUEST_PREAD, norm);
}

// readv and writev (fd, iov, iovcnt) at the file's own offset (`offset` -1), and preadv and
// pwritev at `offset`.
static int64_t io_vectors(KernelTask *task, const GuestHost *host, const uint64_t args[6], int writing,
                          int64_t offset) {
    const GuestMemory *memory = task->process->memory;
    enum { MAX_VECTORS = 1024 };
    int64_t (*transfer)(GuestFdResource, const GuestIOVec *, size_t) = writing ? host->writev : host->readv;
    if (!host->kernel_files && (!transfer || offset >= 0)) return -LINUX_ENOSYS;
    int fd = (int)(uint32_t)args[0];
    if (!guest_fd_file(host->files, fd)) return -LINUX_EBADF;
    if (args[2] > MAX_VECTORS) return -LINUX_EINVAL;
    if (!args[2]) return 0;
    GuestAddress address = {args[1]};
    size_t bytes = (size_t)args[2] * sizeof(GuestIOVec);
    if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) return -LINUX_EFAULT;
    GuestIOVec vectors[MAX_VECTORS];
    memcpy(vectors, guest_memory_data(memory, address.value), bytes);
    size_t count = 0;
    size_t remaining = (size_t)INT32_MAX & ~(memory->page_size - 1);
    while (count < args[2] && remaining) {
        size_t requested = vectors[count].length > remaining ? remaining : (size_t)vectors[count].length;
        size_t valid = guest_memory_prefix(memory, vectors[count].base, requested, writing ? GUEST_READ : GUEST_WRITE);
        if (requested && !valid) {
            if (!count) return -LINUX_EFAULT;
            break;
        }
        vectors[count++].length = valid;
        remaining -= valid;
        if (valid < requested) break;
    }
    GuestFileDescription *file = guest_fd_acquire(host->files, fd);
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = offset >= 0 ? kernel_files_transfer_at(memory, resource, vectors, count, writing, offset)
                     : host->kernel_files ? kernel_files_transfer(host->kernel_files, memory, resource, vectors, count, writing)
                                          : transfer(resource, vectors, count);
    guest_file_release(file);
    return result;
}

// preadv and pwritev (fd, iov, iovcnt, offset, and the offset's high half, which a 64-bit guest
// leaves unused); with `v2`, preadv2 and pwritev2, which take RWF_* flags in args[5] and the
// offset -1 for the file's own.
static int64_t io_vectors_at(KernelTask *task, const GuestHost *host, const uint64_t args[6], int writing, int v2) {
    enum { RWF_HIPRI = 1, RWF_DSYNC = 2, RWF_SYNC = 4 };
    uint32_t flags = v2 ? (uint32_t)args[5] : 0;
    int64_t offset = (int64_t)args[3];
    if (offset < -1 || (offset == -1 && !v2)) return -LINUX_EINVAL;
    // RWF_HIPRI asks for polled completion, which changes nothing here; RWF_NOWAIT and RWF_APPEND
    // are not offered, as by a file that does not support them.
    if (flags & ~(uint32_t)(RWF_HIPRI | RWF_DSYNC | RWF_SYNC)) return -LINUX_EOPNOTSUPP;
    int64_t result = io_vectors(task, host, args, writing, offset);
    // RWF_DSYNC and RWF_SYNC: what was written is on storage before the call returns.
    if (result > 0 && writing && (flags & (RWF_DSYNC | RWF_SYNC))) {
        int64_t synced = operate(task, host, GUEST_FSYNC, args);
        if (synced < 0) result = synced;
    }
    return result;
}

static int dup2_guest(GuestFdTable *files, const uint64_t args[6]) {
    int oldfd = (int)(uint32_t)args[0];
    int newfd = (int)(uint32_t)args[1];
    if (!guest_fd_get(files, oldfd) || newfd < 0 || newfd >= GUEST_FD_LIMIT) return -LINUX_EBADF;
    if (oldfd == newfd) return oldfd;
    return guest_fd_dup_exact(files, oldfd, newfd, 0);
}

static int dup3_guest(GuestFdTable *files, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    if (args[1] >= GUEST_FD_LIMIT || !guest_fd_get(files, fd)) return -LINUX_EBADF;
    if (args[2] & ~KOPEN_CLOEXEC) return -LINUX_EINVAL;
    unsigned flags = args[2] & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    return guest_fd_dup_exact(files, fd, (int)args[1], flags);
}

static int64_t fcntl_guest(KernelTask *task, const GuestHost *host, GuestMachine machine, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    switch (args[1]) {
    case LINUX_F_DUPFD:
    case LINUX_F_DUPFD_CLOEXEC:
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        if (args[2] >= GUEST_FD_LIMIT) return -LINUX_EINVAL;
        return guest_fd_dup(host->files, fd, (int)args[2],
                            args[1] == LINUX_F_DUPFD_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
    case LINUX_F_GETFD: return guest_fd_get_flags(host->files, fd);
    case LINUX_F_SETFD: return guest_fd_set_flags(host->files, fd, (unsigned)args[2]);
    case LINUX_F_GETFL: {
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        int64_t flags = operate(task, host, GUEST_FCNTL, args);
        return flags < 0 ? flags : (int64_t)kernel_open_flags_to_arch(machine, (uint64_t)flags);
    }
    case LINUX_F_SETFL: {
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        uint64_t norm[6] = {
            args[0], args[1], kernel_open_flags_from_arch(machine, args[2]),
            args[3], args[4], args[5],
        };
        return operate(task, host, GUEST_FCNTL, norm);
    }
    default:
        if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
        return operate(task, host, GUEST_FCNTL, args);
    }
}

static int64_t uname_guest(const GuestMemory *memory, GuestAddress address, const char *machine) {
    LinuxUtsname fields = {
        .sysname = "Linux",
        .release = "6.6.0",
        .version = "#1",
    };
    // The node and domain names are the guest's network identity's (core/net/identity.h).
    snprintf(fields.nodename, sizeof(fields.nodename), "%s", kernel_net_identity.hostname);
    snprintf(fields.domainname, sizeof(fields.domainname), "%s", kernel_net_identity.domainname);
    memcpy(fields.machine, machine, strlen(machine) + 1);
    if (guest_memory_prefix(memory, address, sizeof(fields), GUEST_WRITE) != sizeof(fields))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address.value), &fields, sizeof(fields));
    return 0;
}

static int64_t get_limit(const GuestMemory *memory, uint32_t resource, uint64_t address) {
    uint64_t limits[2];
    switch (resource) {
    case 3: // RLIMIT_STACK
        limits[0] = memory->stack.size;
        limits[1] = UINT64_MAX;
        break;
    case 7: // RLIMIT_NOFILE
        limits[0] = limits[1] = GUEST_FD_LIMIT;
        break;
    case 0: case 1: case 2: case 4: case 5: case 6: case 8: case 9:
    case 10: case 11: case 12: case 13: case 14: case 15:
        limits[0] = limits[1] = UINT64_MAX;
        break;
    default: return -LINUX_EINVAL;
    }
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(limits), GUEST_WRITE) != sizeof(limits))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address), limits, sizeof(limits));
    return 0;
}

enum { LINUX_RLIMIT_CORE = 4 };

// RLIMIT_CORE, which the process table keeps (KernelPidRecord.core_limit): the old limits into
// `old_address` and the new ones from `new_address`, each unless 0. -ENOSYS without a table.
static int64_t core_limit(KernelTask *task, uint64_t new_address, uint64_t old_address) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    uint64_t limit[2], old[2];
    if (new_address) {
        if (guest_memory_prefix(memory, (GuestAddress){new_address}, sizeof(limit), GUEST_READ) != sizeof(limit))
            return -LINUX_EFAULT;
        memcpy(limit, guest_memory_data(memory, new_address), sizeof(limit));
    }
    if (old_address &&
        guest_memory_prefix(memory, (GuestAddress){old_address}, sizeof(old), GUEST_WRITE) != sizeof(old))
        return -LINUX_EFAULT;
    int may_raise = kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_RESOURCE);
    int error = kernel_ptable_core_limit(table, task->process->pid, new_address ? limit : NULL, old, may_raise);
    if (error) return error;
    if (old_address) memcpy(guest_memory_data(memory, old_address), old, sizeof(old));
    return 0;
}

static int64_t prlimit_guest(KernelTask *task, const GuestHost *host, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int32_t pid = (int32_t)args[0];
    if (pid && pid != identity(task, host, GUEST_GETPID, args)) return -LINUX_EPERM;
    if ((uint32_t)args[1] == LINUX_RLIMIT_CORE) {
        int64_t result = core_limit(task, args[2], args[3]);
        if (result != -LINUX_ENOSYS) return result;
    }
    if (args[3]) {
        int64_t err = get_limit(memory, (uint32_t)args[1], args[3]);
        if (err < 0) return err;
    }
    if (args[2]) {
        uint64_t new_lim[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(new_lim), GUEST_READ) != sizeof(new_lim))
            return -LINUX_EFAULT;
        memcpy(new_lim, guest_memory_data(memory, args[2]), sizeof(new_lim));
        if (new_lim[0] > new_lim[1]) return -LINUX_EINVAL;
    }
    return 0;
}

typedef struct {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint32_t pad3;
} LinuxSysinfo64;

// splice and tee: Linux's answer for descriptors it cannot splice (EINVAL), for every pair, after
// EBADF. Callers then copy by read and write: Go's io.Copy between sockets tries splice first and
// takes any error but EINVAL as the copy's own (ENOSYS broke every TCP proxy written in Go).
static int64_t splice_guest(const GuestHost *host, uint64_t fd_in, uint64_t fd_out) {
    if (!guest_fd_get(host->files, (int)(uint32_t)fd_in) || !guest_fd_get(host->files, (int)(uint32_t)fd_out))
        return -LINUX_EBADF;
    return -LINUX_EINVAL;
}

static int64_t sysinfo_guest(const GuestMemory *memory, uint64_t address) {
    LinuxSysinfo64 info = {0};
    info.uptime = 3600;
    info.totalram = UINT64_C(16) * 1024 * 1024 * 1024;
    info.freeram  = UINT64_C(8)  * 1024 * 1024 * 1024;
    info.bufferram = UINT64_C(512) * 1024 * 1024;
    info.procs = 64;
    info.mem_unit = 1;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(info), GUEST_WRITE) != sizeof(info))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address), &info, sizeof(info));
    return 0;
}

static char guest_comm_name[16] = "vmia";

void kernel_comm_get(char out[16]) { memcpy(out, guest_comm_name, sizeof(guest_comm_name)); }

void kernel_comm_set(const char *name) {
    size_t i = 0;
    for (; i < 15 && name[i]; ++i) guest_comm_name[i] = name[i];
    guest_comm_name[i] = '\0';
}

static int64_t prctl_guest(const GuestMemory *memory, const uint64_t args[6]) {
    int opt = (int)(uint32_t)args[0];
    switch (opt) {
    case 1: // PR_SET_PDEATHSIG
    case 4: // PR_SET_DUMPABLE
    case 29: // PR_SET_TIMERSLACK
    case 0x53564d41: // PR_SET_VMA (PartitionAlloc)
        return 0;
    case 3: // PR_GET_DUMPABLE
        return 1;
    case 21: // PR_GET_SECCOMP
        return 0;
    case 30: // PR_GET_TIMERSLACK
        return 50000;
    case 15: { // PR_SET_NAME
        if (guest_memory_prefix(memory, (GuestAddress){args[1]}, 1, GUEST_READ) < 1) return -LINUX_EFAULT;
        const char *src = guest_memory_data(memory, args[1]);
        size_t i = 0;
        for (; i < 15 && src[i]; ++i) guest_comm_name[i] = src[i];
        guest_comm_name[i] = '\0';
        return 0;
    }
    case 16: { // PR_GET_NAME
        if (guest_memory_prefix(memory, (GuestAddress){args[1]}, 16, GUEST_WRITE) != 16) return -LINUX_EFAULT;
        memcpy(guest_memory_data(memory, args[1]), guest_comm_name, 16);
        return 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

// prctl: the credential options are core/sys_cred.h's, the subreaper the process table's, the rest
// prctl_guest's.
static int64_t prctl_task(KernelTask *task, const uint64_t args[6]) {
    enum { PR_GET_DUMPABLE = 3, PR_SET_DUMPABLE = 4, PR_SET_NAME = 15, PR_SET_CHILD_SUBREAPER = 36,
           PR_GET_CHILD_SUBREAPER = 37 };
    int option = (int)(uint32_t)args[0];
    int64_t credentials = kernel_sys_prctl_cred(task, args);
    if (credentials != -LINUX_ENOSYS) return credentials;
    KernelProcessTable *table = kernel_process_table(task->process);
    // Whether the process dumps core (KernelPidRecord.dumpable): the guest sets 0 or 1 only.
    if (option == PR_GET_DUMPABLE && table) return kernel_ptable_dumpable(table, task->process->pid, -1);
    if (option == PR_SET_DUMPABLE && table) {
        if (args[1] > 1) return -LINUX_EINVAL;
        int dumpable = kernel_ptable_dumpable(table, task->process->pid, (int)args[1]);
        return dumpable < 0 ? dumpable : 0;
    }
    if ((option == PR_SET_CHILD_SUBREAPER || option == PR_GET_CHILD_SUBREAPER) && kernel_process_table(task->process))
        return kernel_child_subreaper(task, option == PR_SET_CHILD_SUBREAPER, args[1]);
    int64_t result = prctl_guest(task->process->memory, args);
    // The thread's new name is what other processes see in /proc/PID/comm.
    if (option == PR_SET_NAME && !result && table) kernel_ptable_set_comm(table, task->tid, guest_comm_name);
    return result;
}

// sched_getaffinity (pid, len, mask): every CPU the guest is shown (kernel_online_cpus), in a mask
// of one 64-bit word, as a kernel with 64 CPU ids would write it.
static int64_t sched_getaffinity_guest(const GuestMemory *memory, const uint64_t args[6]) {
    size_t len = (size_t)args[1];
    if (len < sizeof(uint64_t) || len % sizeof(uint64_t)) return -LINUX_EINVAL;
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(uint64_t), GUEST_WRITE) != sizeof(uint64_t))
        return -LINUX_EFAULT;
    int cpus = kernel_online_cpus();
    uint64_t mask = cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1;
    memcpy(guest_memory_data(memory, args[2]), &mask, sizeof(mask));
    return (int64_t)sizeof(uint64_t);
}

// sched_getparam (pid, param): priority 0, SCHED_OTHER's.
static int64_t sched_getparam_guest(const GuestMemory *memory, uint64_t address) {
    int32_t zero = 0;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(zero), GUEST_WRITE) != sizeof(zero))
        return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address), &zero, sizeof(zero));
    return 0;
}

// getcpu (cpu, node, cache): CPU 0 of node 0. The guest's threads are not tied to a CPU it could
// name, and callers (the JVM, allocators with per-CPU caches) want any valid id.
static int64_t getcpu_guest(const GuestMemory *memory, const uint64_t args[6]) {
    uint32_t zero = 0;
    for (int i = 0; i < 2; ++i) {
        if (!args[i]) continue;
        if (guest_memory_prefix(memory, (GuestAddress){args[i]}, sizeof(zero), GUEST_WRITE) != sizeof(zero))
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(memory, args[i]), &zero, sizeof(zero));
    }
    return 0;
}

static int64_t epoll_control(KernelTask *task, const GuestHost *host,
                             const uint64_t args[6], size_t data_offset) {
    const GuestMemory *memory = task->process->memory;
    if (!host->events || !host->events->control) return -LINUX_ENOSYS;
    int operation = (int)(uint32_t)args[1];
    GuestFdEvent event = {0};
    if (operation != GUEST_EVENT_DEL) {
        size_t size = data_offset + sizeof(event.data);
        if (guest_memory_prefix(memory, (GuestAddress){args[3]}, size, GUEST_READ) != size)
            return -LINUX_EFAULT;
        const unsigned char *source = guest_memory_data(memory, args[3]);
        memcpy(&event.flags, source, sizeof(event.flags));
        memcpy(&event.data, source + data_offset, sizeof(event.data));
    }
    return host->events->control((int)(uint32_t)args[0], operation, (int)(uint32_t)args[2], event);
}

static int64_t epoll_wait_guest(KernelTask *task, const GuestHost *host,
                                const uint64_t args[6], size_t data_offset, int masked) {
    const GuestMemory *memory = task->process->memory;
    if (!host->events || !host->events->wait) return -LINUX_ENOSYS;
    int set_mask = masked && args[4];
    uint64_t mask = 0;
    if (set_mask) {
        if (args[5] != sizeof(mask)) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){args[4]}, sizeof(mask), GUEST_READ) != sizeof(mask))
            return -LINUX_EFAULT;
        memcpy(&mask, guest_memory_data(memory, args[4]), sizeof(mask));
    }
    size_t size = data_offset + sizeof(uint64_t);
    int limit = (int)(uint32_t)args[2];
    if (limit <= 0 || (size_t)limit > INT32_MAX / size) return -LINUX_EINVAL;
    if (limit > GUEST_FD_LIMIT) limit = GUEST_FD_LIMIT;
    GuestAddress address = {args[1]};
    if (guest_memory_prefix(memory, address, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    GuestFdEvent stack_events[64];
    GuestFdEvent *events = (size_t)limit <= 64 ? stack_events : malloc((size_t)limit * sizeof(*events));
    if (!events) return -LINUX_ENOMEM;
    if (set_mask) kernel_signal_wait_mask_begin(task, mask);
    int64_t count = host->events->wait((int)(uint32_t)args[0], events, (size_t)limit,
                                        (int)(uint32_t)args[3]);
    if (set_mask) kernel_signal_wait_mask_end(task, count);
    if (count <= 0) {
        if (events != stack_events) free(events);
        return count;
    }
    // The host wait can release the FD and memory locks. Check the output again.
    if (guest_memory_prefix(memory, address, (size_t)count * size, GUEST_WRITE) != (size_t)count * size) {
        if (events != stack_events) free(events);
        return -LINUX_EFAULT;
    }
    unsigned char *output = guest_memory_data(memory, address.value);
    for (int64_t index = 0; index < count; ++index, output += size) {
        memset(output, 0, size);
        memcpy(output, &events[index].flags, sizeof(events[index].flags));
        memcpy(output + data_offset, &events[index].data, sizeof(events[index].data));
    }
    if (events != stack_events) free(events);
    return count;
}

static int64_t poll_guest(KernelTask *task, const GuestHost *host,
                          const uint64_t args[6], int precise) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining = -1;
    int64_t timeout[2];
    GuestAddress time_address = {0};
    int set_mask = 0;
    uint64_t sigmask = 0;
    if (precise) {
        if (args[3]) {
            if (args[4] != sizeof(sigmask)) return -LINUX_EINVAL;
                if (guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(sigmask), GUEST_READ) != sizeof(sigmask))
                return -LINUX_EFAULT;
            memcpy(&sigmask, guest_memory_data(memory, args[3]), sizeof(sigmask));
            set_mask = 1;
        }
        time_address.value = args[2];
        if (time_address.value) {
            if (guest_memory_prefix(memory, time_address, sizeof(timeout), GUEST_READ) != sizeof(timeout))
                return -LINUX_EFAULT;
            memcpy(timeout, guest_memory_data(memory, time_address.value), sizeof(timeout));
            if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= 1000000000) return -LINUX_EINVAL;
            remaining = timeout[0] > (INT64_MAX - timeout[1]) / 1000000000 ?
                INT64_MAX : timeout[0] * 1000000000 + timeout[1];
        }
    } else if ((int32_t)args[2] >= 0) {
        remaining = (int64_t)(int32_t)args[2] * 1000000;
    }
    if (!host->events || !host->events->poll)
        return remaining == 0 ? operate(task, host, GUEST_POLL_NOW, args) : -LINUX_ENOSYS;

    _Static_assert(sizeof(GuestPollFd) == 8, "Linux pollfd layout");
    uint32_t count = (uint32_t)args[1];
    if (count > GUEST_FD_LIMIT) return -LINUX_EINVAL;
    GuestAddress address = {args[0]};
    size_t bytes = count * sizeof(GuestPollFd);
    GuestPollFd stack_fds[64];
    GuestPollFd *fds = count <= 64 ? stack_fds : malloc(bytes);
    if (!fds) return -LINUX_ENOMEM;
    if (bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) {
            if (fds != stack_fds) free(fds);
            return -LINUX_EFAULT;
        }
        memcpy(fds, guest_memory_data(memory, address.value), bytes);
    }
    if (set_mask) kernel_signal_wait_mask_begin(task, sigmask);
    int64_t result = host->events->poll(fds, count, &remaining);
    if (set_mask) kernel_signal_wait_mask_end(task, result);
    if (result >= 0 && bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_WRITE) != bytes) {
            result = -LINUX_EFAULT;
        } else {
            unsigned char *output = guest_memory_data(memory, address.value);
            for (uint32_t index = 0; index < count; ++index, output += sizeof(GuestPollFd))
                memcpy(output + offsetof(GuestPollFd, revents), &fds[index].revents, sizeof(fds[index].revents));
        }
    }
    if (fds != stack_fds) free(fds);
    if (time_address.value && (timeout[0] || timeout[1]) &&
        guest_memory_prefix(memory, time_address, sizeof(timeout), GUEST_WRITE) == sizeof(timeout)) {
        timeout[0] = remaining / 1000000000;
        timeout[1] = remaining % 1000000000;
        memcpy(guest_memory_data(memory, time_address.value), timeout, sizeof(timeout));
    }
    return result;
}

// select and pselect6 through the host's poll: `nfds` and the three fd sets at args[0..3], with
// *remaining_ns the time to wait (-1 for no limit), updated, and `mask` the signal mask to wait
// with (NULL for the thread's own). Returns the number of bits set or a negative errno.
static int64_t select_fds(KernelTask *task, const GuestHost *host, const uint64_t args[6], int64_t *remaining_ns,
                          const uint64_t *mask) {
    const GuestMemory *memory = task->process->memory;
    if (!host->events || !host->events->poll) return -LINUX_ENOSYS;
    int32_t nfds = (int32_t)args[0];
    if (nfds < 0) return -LINUX_EINVAL;
    if (nfds > GUEST_FD_LIMIT) nfds = GUEST_FD_LIMIT; // no descriptor lies above it

    size_t set_bytes = ((size_t)nfds + 7) / 8;
    unsigned char in_sets[3][GUEST_FD_LIMIT / 8];
    unsigned char out_sets[3][GUEST_FD_LIMIT / 8];
    memset(in_sets, 0, sizeof(in_sets));
    memset(out_sets, 0, sizeof(out_sets));
    for (int s = 0; s < 3; ++s) {
        if (!args[1 + s] || !set_bytes) continue;
        if (guest_memory_prefix(memory, (GuestAddress){args[1 + s]}, set_bytes, GUEST_READ) != set_bytes)
            return -LINUX_EFAULT;
        memcpy(in_sets[s], guest_memory_data(memory, args[1 + s]), set_bytes);
    }

    GuestPollFd stack_fds[64];
    GuestPollFd *fds = nfds <= 64 ? stack_fds : malloc((size_t)nfds * sizeof(*fds));
    if (!fds) return -LINUX_ENOMEM;
    uint32_t count = 0;
    for (int32_t fd = 0; fd < nfds; ++fd) {
        uint8_t bit = (uint8_t)(1u << (fd & 7));
        size_t byte = (size_t)(fd >> 3);
        int16_t ev = 0;
        if (args[1] && (in_sets[0][byte] & bit)) ev |= 0x001; // POLLIN
        if (args[2] && (in_sets[1][byte] & bit)) ev |= 0x004; // POLLOUT
        if (args[3] && (in_sets[2][byte] & bit)) ev |= 0x002; // POLLPRI
        if (ev) fds[count++] = (GuestPollFd){.fd = fd, .events = ev, .revents = 0};
    }

    if (mask) kernel_signal_wait_mask_begin(task, *mask);
    int64_t result = host->events->poll(fds, count, remaining_ns);
    if (mask) kernel_signal_wait_mask_end(task, result);
    if (result < 0) {
        if (fds != stack_fds) free(fds);
        return result;
    }

    int64_t ready_bits = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (fds[i].revents & 0x020) {
            if (fds != stack_fds) free(fds);
            return -LINUX_EBADF; // POLLNVAL
        }
        int32_t fd = fds[i].fd;
        uint8_t bit = (uint8_t)(1u << (fd & 7));
        size_t byte = (size_t)(fd >> 3);
        if ((fds[i].events & 0x001) && (fds[i].revents & (0x001 | 0x010 | 0x008))) {
            out_sets[0][byte] |= bit;
            ++ready_bits;
        }
        if ((fds[i].events & 0x004) && (fds[i].revents & (0x004 | 0x008))) {
            out_sets[1][byte] |= bit;
            ++ready_bits;
        }
        if ((fds[i].events & 0x002) && (fds[i].revents & 0x002)) {
            out_sets[2][byte] |= bit;
            ++ready_bits;
        }
    }
    if (fds != stack_fds) free(fds);
    for (int s = 0; s < 3; ++s) {
        if (!args[1 + s] || !set_bytes) continue;
        if (guest_memory_prefix(memory, (GuestAddress){args[1 + s]}, set_bytes, GUEST_WRITE) != set_bytes)
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(memory, args[1 + s]), out_sets[s], set_bytes);
    }
    return ready_bits;
}

// The timeout of select or pselect6 at `address`, a timeval (`unit` 1000 nanoseconds) or a
// timespec (1), in nanoseconds: -1 for none (a null pointer).
static int read_select_timeout(const GuestMemory *memory, uint64_t address, int64_t unit, int64_t *out) {
    int64_t value[2];
    *out = -1;
    if (!address) return 0;
    if (guest_copy_in(memory, address, value, sizeof(value))) return -LINUX_EFAULT;
    if (value[0] < 0 || value[1] < 0 || value[1] >= 1000000000 / unit) return -LINUX_EINVAL;
    *out = value[0] > (INT64_MAX - value[1] * unit) / 1000000000 ? INT64_MAX : value[0] * 1000000000 + value[1] * unit;
    return 0;
}

// What is left of the timeout goes back to the guest, as Linux does for select and pselect6.
static void write_select_timeout(const GuestMemory *memory, uint64_t address, int64_t unit, int64_t remaining) {
    if (!address || remaining < 0) return;
    int64_t value[2] = {remaining / 1000000000, remaining % 1000000000 / unit};
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(value), GUEST_WRITE) == sizeof(value))
        memcpy(guest_memory_data(memory, address), value, sizeof(value));
}

static int64_t select_guest(KernelTask *task, const GuestHost *host, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining;
    int error = read_select_timeout(memory, args[4], 1000, &remaining);
    if (error) return error;
    int64_t result = select_fds(task, host, args, &remaining, NULL);
    write_select_timeout(memory, args[4], 1000, remaining);
    return result;
}

static int64_t pselect_guest(KernelTask *task, const GuestHost *host, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining;
    int error = read_select_timeout(memory, args[4], 1, &remaining);
    if (error) return error;
    uint64_t mask = 0;
    int set_mask = 0;
    if (args[5]) {
        uint64_t sigarg[2];
        if (guest_copy_in(memory, args[5], sigarg, sizeof(sigarg))) return -LINUX_EFAULT;
        if (sigarg[0]) {
            if (sigarg[1] != sizeof(mask)) return -LINUX_EINVAL;
            if (guest_copy_in(memory, sigarg[0], &mask, sizeof(mask))) return -LINUX_EFAULT;
            set_mask = 1;
        }
    }
    int64_t result = select_fds(task, host, args, &remaining, set_mask ? &mask : NULL);
    write_select_timeout(memory, args[4], 1, remaining);
    return result;
}

static int64_t chroot_guest(const GuestMemory *memory, uint64_t path_addr) {
    char p[256];
    int err = guest_copy_string(memory, path_addr, p, sizeof(p));
    if (err) return err;
    if (!strcmp(p, "/") || !strcmp(p, ".")) return 0;
    return -LINUX_EPERM;
}

static int64_t signalfd_guest(KernelTask *task, const GuestHost *host,
                              const uint64_t args[6], int has_flags) {
    const GuestMemory *memory = task->process->memory;
    if (args[2] != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t mask;
    if (guest_copy_in(memory, args[1], &mask, sizeof(mask))) return -LINUX_EFAULT;
    return kernel_signalfd(host->files, task->process, (int)(int32_t)args[0], mask, has_flags ? (unsigned)args[3] : 0);
}

static int64_t inotify_init_guest(const GuestHost *host, uint32_t flags) {
    if (flags & ~(uint32_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -LINUX_EINVAL;
    if (!host->events || !host->events->counter) return -LINUX_ENOSYS;
    // Reuse a zero-count eventfd: pollable/epollable, read returns EAGAIN when nonblocking,
    // and cleanly satisfies Chromium's FilePathWatcher / DnsConfigServicePosix watch setup.
    return host->events->counter(0, flags);
}

static int64_t inotify_add_watch_guest(const GuestHost *host, int fd) {
    static _Atomic int next_wd = 1;
    if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
    int wd = atomic_fetch_add_explicit(&next_wd, 1, memory_order_relaxed);
    if (wd <= 0) wd = 1;
    return wd;
}

static int64_t inotify_rm_watch_guest(const GuestHost *host, int fd) {
    if (!guest_fd_get(host->files, fd)) return -LINUX_EBADF;
    return 0;
}

static GuestSyscallResult dispatch_aarch64(KernelTask *task, const GuestHost *host,
                                           const GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t *args = call->args;
    switch (call->number) {
    case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
        return (GuestSyscallResult){.value = xattr(task, host, call->number - 5, args)};
    case 39: return (GuestSyscallResult){.value = operate(task, host, GUEST_UMOUNT, args)};
    case 40: return (GuestSyscallResult){.value = operate(task, host, GUEST_MOUNT, args)};
    case 17: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETCWD, args)};
    case 19: return (GuestSyscallResult){.value = host->events && host->events->counter
        ? host->events->counter((uint32_t)args[0], (uint32_t)args[1]) : -LINUX_ENOSYS};
    case 20: return (GuestSyscallResult){.value = host->events && host->events->create
        ? host->events->create((uint32_t)args[0]) : -LINUX_ENOSYS};
    case 21: return (GuestSyscallResult){.value = epoll_control(task, host, args, 8)};
    case 22: return (GuestSyscallResult){.value = epoll_wait_guest(task, host, args, 8, 1)};
    case 23: return (GuestSyscallResult){.value = guest_fd_dup(host->files, (int)(uint32_t)args[0], 0, 0)};
    case 24: return (GuestSyscallResult){.value = dup3_guest(host->files, args)};
    case 25: return (GuestSyscallResult){.value = fcntl_guest(task, host, GUEST_AARCH64, args)};
    case 26: return (GuestSyscallResult){.value = inotify_init_guest(host, (uint32_t)args[0])};
    case 27: return (GuestSyscallResult){.value = inotify_add_watch_guest(host, (int)(uint32_t)args[0])};
    case 28: return (GuestSyscallResult){.value = inotify_rm_watch_guest(host, (int)(uint32_t)args[0])};
    case 29: return (GuestSyscallResult){.value = ioctl_guest(task, host, args)};
    case 32: return (GuestSyscallResult){.value = operate(task, host, GUEST_FLOCK, args)};
    case 33: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKNODAT, args)};
    case 34: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKDIRAT, args)};
    case 35: return (GuestSyscallResult){.value = operate(task, host, GUEST_UNLINKAT, args)};
    case 36: return (GuestSyscallResult){.value = operate(task, host, GUEST_SYMLINKAT, args)};
    case 37: return (GuestSyscallResult){.value = operate(task, host, GUEST_LINKAT, args)};
    case 38: return (GuestSyscallResult){.value = operate(task, host, GUEST_RENAMEAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3]})};
    case 43: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATFS, args)};
    case 44: return (GuestSyscallResult){.value = operate(task, host, GUEST_FSTATFS, args)};
    case 45: return (GuestSyscallResult){.value = operate(task, host, GUEST_TRUNCATE, args)};
    case 46: return (GuestSyscallResult){.value = operate(task, host, GUEST_FTRUNCATE, args)};
    case 47: return (GuestSyscallResult){.value = operate(task, host, GUEST_FALLOCATE, args)};
    case 48: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCESSAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 49: return (GuestSyscallResult){.value = operate(task, host, GUEST_CHDIR, args)};
    case 50: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHDIR, args)};
    case 51: return (GuestSyscallResult){.value = chroot_guest(memory, args[0])};
    case 52: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMOD, args)};
    case 53: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMODAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 54: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHOWNAT, args)};
    case 55: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHOWN, args)};
    case 56: return (GuestSyscallResult){.value = operate(task, host, GUEST_OPENAT,
        (const uint64_t[6]){args[0], args[1], kernel_open_flags_from_aarch64(args[2]), args[3]})};
    case 57: return (GuestSyscallResult){.value = guest_fd_close(host->files, (int)(uint32_t)args[0])};
    case 59: return (GuestSyscallResult){.value = operate(task, host, GUEST_PIPE, args)};
    case 61: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 62: return (GuestSyscallResult){.value = operate(task, host, GUEST_LSEEK, args)};
    case 63: return (GuestSyscallResult){.value = read_write(task, host, call, 0)};
    case 64: return (GuestSyscallResult){.value = read_write(task, host, call, 1)};
    case 65: return (GuestSyscallResult){.value = io_vectors(task, host, args, 0, -1)};
    case 66: return (GuestSyscallResult){.value = io_vectors(task, host, args, 1, -1)};
    case 67: return (GuestSyscallResult){.value = pread_pwrite(task, host, args, 0)};
    case 68: return (GuestSyscallResult){.value = pread_pwrite(task, host, args, 1)};
    case 69: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 0, 0)};
    case 70: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 1, 0)};
    case 72: return (GuestSyscallResult){.value = pselect_guest(task, host, args)};
    case 73: return (GuestSyscallResult){.value = poll_guest(task, host, args, 1)};
    case 74: return (GuestSyscallResult){.value = signalfd_guest(task, host, args, 1)};
    case 78: return (GuestSyscallResult){.value = operate(task, host, GUEST_READLINKAT, args)};
    case 79: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATAT, args)};
    case 80: return (GuestSyscallResult){.value = operate(task, host, GUEST_FSTAT, args)};
    case 82: case 83: return (GuestSyscallResult){.value = operate(task, host, GUEST_FSYNC, args)};
    case 85: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_CREATE, args)};
    case 86: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_SET, args)};
    case 87: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_GET, args)};
    case 88: return (GuestSyscallResult){.value = operate(task, host, GUEST_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], KERNEL_TIMES_TIMESPEC})};
    case 90: return (GuestSyscallResult){.value = kernel_sys_capget(task, args[0], args[1])};
    case 91: return (GuestSyscallResult){.value = kernel_sys_capset(task, args[0], args[1])};
    case 93: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_THREAD};
    case 94: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_PROCESS};
    case 95: return (GuestSyscallResult){.value = waitid_guest(task, args)};
    case 96: return (GuestSyscallResult){.value = identity(task, host, GUEST_SET_TID_ADDRESS, args)};
    case 98: return (GuestSyscallResult){.value = futex_guest(task, host, args)};
    case 99: return (GuestSyscallResult){.value = robust_list(task, host, GUEST_SET_ROBUST_LIST, args)};
    case 100: return (GuestSyscallResult){.value = robust_list(task, host, GUEST_GET_ROBUST_LIST, args)};
    case 101: return (GuestSyscallResult){.value = operate(task, host, GUEST_NANOSLEEP, args)};
    case 102: return (GuestSyscallResult){.value = operate(task, host, GUEST_ITIMER,
        (const uint64_t[6]){0, args[0], args[1], 0})}; // getitimer
    case 103: return (GuestSyscallResult){.value = operate(task, host, GUEST_ITIMER,
        (const uint64_t[6]){1, args[0], args[1], args[2]})}; // setitimer
    case 113: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_GETTIME, args)};
    case 114: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_GETRES, args)};
    case 115: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_NANOSLEEP, args)};
    case 118: case 119: return (GuestSyscallResult){.value = 0}; // sched_setparam / sched_setscheduler
    case 120: return (GuestSyscallResult){.value = 0}; // sched_getscheduler (SCHED_OTHER)
    case 121: return (GuestSyscallResult){.value = sched_getparam_guest(memory, args[1])};
    case 122: return (GuestSyscallResult){.value = 0}; // sched_setaffinity
    case 123: return (GuestSyscallResult){.value = sched_getaffinity_guest(memory, args)};
    case 124: return (GuestSyscallResult){.value = operate(task, host, GUEST_YIELD, args)};
    case 125: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 99 : 0}; // sched_get_priority_max
    case 126: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 1 : 0};  // sched_get_priority_min
    case 129: return (GuestSyscallResult){.value = kernel_kill(task, args[0], args[1])};
    case 130: return (GuestSyscallResult){.value = kernel_tkill(task, args[0], args[1])};
    case 131: return (GuestSyscallResult){.value = kernel_tgkill(task, args[0], args[1], args[2])};
    case 132: return (GuestSyscallResult){.value = kernel_sigaltstack(task, args[0], args[1])};
    case 133: return (GuestSyscallResult){.value = kernel_sigsuspend(task, args[0], args[1])};
    case 134: return (GuestSyscallResult){.value = kernel_sigaction(task, args[0], args[1], args[2], args[3])};
    case 135: return (GuestSyscallResult){.value = kernel_sigprocmask(task, args[0], args[1], args[2], args[3])};
    case 136: return (GuestSyscallResult){.value = kernel_sigpending(task, args[0], args[1])};
    case 137: return (GuestSyscallResult){.value = kernel_sigtimedwait(task, args[0], args[1], args[2], args[3])};
    case 138: return (GuestSyscallResult){.value = kernel_rt_sigqueueinfo(task, args[0], args[1], args[2])};
    case 139: return (GuestSyscallResult){.value = kernel_sigreturn(task)};
    case 140: return (GuestSyscallResult){.value = 0}; // setpriority
    case 141: return (GuestSyscallResult){.value = 20}; // getpriority (nice 0)
    case 143: return (GuestSyscallResult){.value = kernel_sys_setregid(task, args[0], args[1])};
    case 144: return (GuestSyscallResult){.value = kernel_sys_setgid(task, args[0])};
    case 145: return (GuestSyscallResult){.value = kernel_sys_setreuid(task, args[0], args[1])};
    case 146: return (GuestSyscallResult){.value = kernel_sys_setuid(task, args[0])};
    case 147: return (GuestSyscallResult){.value = kernel_sys_setresuid(task, args[0], args[1], args[2])};
    case 148: return (GuestSyscallResult){.value = kernel_sys_getresuid(task, args[0], args[1], args[2])};
    case 149: return (GuestSyscallResult){.value = kernel_sys_setresgid(task, args[0], args[1], args[2])};
    case 150: return (GuestSyscallResult){.value = kernel_sys_getresgid(task, args[0], args[1], args[2])};
    case 151: return (GuestSyscallResult){.value = kernel_sys_setfsuid(task, args[0])};
    case 152: return (GuestSyscallResult){.value = kernel_sys_setfsgid(task, args[0])};
    case 154: return (GuestSyscallResult){.value = job_control(task, host, GUEST_SETPGID, args)};
    case 155: return (GuestSyscallResult){.value = job_control(task, host, GUEST_GETPGID, args)};
    case 156: return (GuestSyscallResult){.value = job_control(task, host, GUEST_GETSID, args)};
    case 157: return (GuestSyscallResult){.value = job_control(task, host, GUEST_SETSID, args)};
    case 158: return (GuestSyscallResult){.value = kernel_sys_getgroups(task, args[0], args[1])};
    case 159: return (GuestSyscallResult){.value = kernel_sys_setgroups(task, args[0], args[1])};
    case 160: return (GuestSyscallResult){.value = uname_guest(memory, (GuestAddress){args[0]}, "aarch64")};
    case 163: { // getrlimit
        if ((uint32_t)args[0] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = core_limit(task, 0, args[1])};
        int64_t r = operate(task, host, GUEST_RLIMIT, (const uint64_t[6]){0, args[0], 0, args[1]});
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? get_limit(memory, (uint32_t)args[0], args[1]) : r};
    }
    case 164: { // setrlimit
        if ((uint32_t)args[0] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = core_limit(task, args[1], 0)};
        int64_t r = operate(task, host, GUEST_RLIMIT, (const uint64_t[6]){0, args[0], args[1], 0});
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? 0 : r};
    }
    case 165: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETRUSAGE, args)};
    case 166: return (GuestSyscallResult){.value = operate(task, host, GUEST_UMASK, args)};
    case 167: return (GuestSyscallResult){.value = prctl_task(task, args)};
    case 168: return (GuestSyscallResult){.value = getcpu_guest(memory, args)};
    case 169: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETTIMEOFDAY, args)};
    case 172: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETPID, args)};
    case 173: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETPPID, args)};
    case 174: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETUID)};
    case 175: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEUID)};
    case 176: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETGID)};
    case 177: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEGID)};
    case 178: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETTID, args)};
    case 179: return (GuestSyscallResult){.value = sysinfo_guest(memory, args[0])};
    case 76: return (GuestSyscallResult){.value = splice_guest(host, args[0], args[2])}; // splice
    case 77: return (GuestSyscallResult){.value = splice_guest(host, args[0], args[1])}; // tee
    case 186: case 187: case 188: case 189: // msgget, msgctl, msgrcv, msgsnd
    case 190: case 191: case 192: case 193: // semget, semctl, semtimedop, semop
    case 194: case 195: case 196: case 197: // shmget, shmctl, shmat, shmdt
        return (GuestSyscallResult){.value = operate(task, host, GUEST_SYSV_IPC,
            (const uint64_t[6]){call->number - 186, args[0], args[1], args[2], args[3], args[4]})};
    case 198: return (GuestSyscallResult){.value = operate(task, host, GUEST_SOCKET, args)};
    case 199: return (GuestSyscallResult){.value = operate(task, host, GUEST_SOCKETPAIR, args)};
    case 200: return (GuestSyscallResult){.value = operate(task, host, GUEST_BIND, args)};
    case 201: return (GuestSyscallResult){.value = operate(task, host, GUEST_LISTEN, args)};
    case 202: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCEPT4,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 203: return (GuestSyscallResult){.value = operate(task, host, GUEST_CONNECT, args)};
    case 204: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETSOCKNAME, args)};
    case 205: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETPEERNAME, args)};
    case 206: return (GuestSyscallResult){.value = operate(task, host, GUEST_SENDTO, args)};
    case 207: return (GuestSyscallResult){.value = operate(task, host, GUEST_RECVFROM, args)};
    case 208: return (GuestSyscallResult){.value = operate(task, host, GUEST_SETSOCKOPT, args)};
    case 209: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETSOCKOPT, args)};
    case 210: return (GuestSyscallResult){.value = operate(task, host, GUEST_SHUTDOWN, args)};
    case 211: return (GuestSyscallResult){.value = operate(task, host, GUEST_SENDMSG, args)};
    case 212: return (GuestSyscallResult){.value = operate(task, host, GUEST_RECVMSG, args)};
    case 214: return (GuestSyscallResult){.value = operate(task, host, GUEST_BRK, args)};
    case 215: return (GuestSyscallResult){.value = operate(task, host, GUEST_MUNMAP, args)};
    case 216: return (GuestSyscallResult){.value = operate(task, host, GUEST_MREMAP, args)};
    case 220: return (GuestSyscallResult){.value = clone_syscall(task, host, GUEST_AARCH64, args)};
    case 221: return (GuestSyscallResult){.value = operate(task, host, GUEST_EXECVE, args)};
    case 222: return (GuestSyscallResult){.value = operate(task, host, GUEST_MMAP, args)};
    case 226: return (GuestSyscallResult){.value = operate(task, host, GUEST_MPROTECT, args)};
    case 227: return (GuestSyscallResult){.value = operate(task, host, GUEST_MSYNC, args)};
    case 228: case 229: return (GuestSyscallResult){.value = 0}; // mlock, munlock
    case 230: return (GuestSyscallResult){.value = (args[0] == 0 || (args[0] & ~UINT64_C(7))) ? -LINUX_EINVAL : 0}; // mlockall
    case 231: return (GuestSyscallResult){.value = 0}; // munlockall
    case 232: return (GuestSyscallResult){.value = operate(task, host, GUEST_MINCORE, args)};
    case 233: return (GuestSyscallResult){.value = operate(task, host, GUEST_MADVISE, args)};
    case 240: return (GuestSyscallResult){.value = kernel_rt_tgsigqueueinfo(task, args[0], args[1], args[2], args[3])};
    case 242: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCEPT4, args)};
    case 260: return (GuestSyscallResult){.value = identity(task, host, GUEST_WAIT, args)};
    case 261: {
        if ((uint32_t)args[1] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = prlimit_guest(task, host, args)};
        int64_t r = operate(task, host, GUEST_RLIMIT, args);
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? prlimit_guest(task, host, args) : r};
    }
    case 276: return (GuestSyscallResult){.value = operate(task, host, GUEST_RENAMEAT, args)};
    case 286: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 0, 1)};
    case 287: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 1, 1)};
    case 278: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETRANDOM, args)};
    case 279: return (GuestSyscallResult){.value = operate(task, host, GUEST_MEMFD_CREATE, args)};
    case 291: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATX, args)};
    case 439: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCESSAT, args)};
    case 452: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMODAT, args)};
    // Explicitly unsupported modern syscalls with safe libc fallbacks:
    case 283: // membarrier
    case 293: // rseq
    case 425: // io_uring_setup
    case 435: // clone3
    case 437: // openat2
    default:
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}

static GuestSyscallResult dispatch_x86_64(KernelTask *task, const GuestHost *host,
                                          const GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t *args = call->args;
    switch (call->number) {
    case 0:  return (GuestSyscallResult){.value = read_write(task, host, call, 0)};
    case 1:  return (GuestSyscallResult){.value = read_write(task, host, call, 1)};
    case 2:  return (GuestSyscallResult){.value = operate(task, host, GUEST_OPENAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            kernel_open_flags_from_x86_64(args[1]), args[2]})};
    case 3:  return (GuestSyscallResult){.value = guest_fd_close(host->files, (int)(uint32_t)args[0])};
    case 4: case 6: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1],
                            call->number == 6 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0})};
    case 5:  return (GuestSyscallResult){.value = operate(task, host, GUEST_FSTAT, args)};
    case 7:  return (GuestSyscallResult){.value = poll_guest(task, host, args, 0)};
    case 8:  return (GuestSyscallResult){.value = operate(task, host, GUEST_LSEEK, args)};
    case 9:  return (GuestSyscallResult){.value = operate(task, host, GUEST_MMAP, args)};
    case 10: return (GuestSyscallResult){.value = operate(task, host, GUEST_MPROTECT, args)};
    case 11: return (GuestSyscallResult){.value = operate(task, host, GUEST_MUNMAP, args)};
    case 12: return (GuestSyscallResult){.value = operate(task, host, GUEST_BRK, args)};
    case 13: return (GuestSyscallResult){.value = kernel_sigaction(task, args[0], args[1], args[2], args[3])};
    case 14: return (GuestSyscallResult){.value = kernel_sigprocmask(task, args[0], args[1], args[2], args[3])};
    case 15: return (GuestSyscallResult){.value = kernel_sigreturn(task)};
    case 16: return (GuestSyscallResult){.value = ioctl_guest(task, host, args)};
    case 17: return (GuestSyscallResult){.value = pread_pwrite(task, host, args, 0)};
    case 18: return (GuestSyscallResult){.value = pread_pwrite(task, host, args, 1)};
    case 19: return (GuestSyscallResult){.value = io_vectors(task, host, args, 0, -1)};
    case 20: return (GuestSyscallResult){.value = io_vectors(task, host, args, 1, -1)};
    case 21: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCESSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})};
    case 22: return (GuestSyscallResult){.value = operate(task, host, GUEST_PIPE, (const uint64_t[6]){args[0]})};
    case 23: return (GuestSyscallResult){.value = select_guest(task, host, args)};
    case 24: return (GuestSyscallResult){.value = operate(task, host, GUEST_YIELD, args)};
    case 25: return (GuestSyscallResult){.value = operate(task, host, GUEST_MREMAP, args)};
    case 26: return (GuestSyscallResult){.value = operate(task, host, GUEST_MSYNC, args)};
    case 27: return (GuestSyscallResult){.value = operate(task, host, GUEST_MINCORE, args)};
    case 28: return (GuestSyscallResult){.value = operate(task, host, GUEST_MADVISE, args)};
    case 32: return (GuestSyscallResult){.value = guest_fd_dup(host->files, (int)(uint32_t)args[0], 0, 0)};
    case 33: return (GuestSyscallResult){.value = dup2_guest(host->files, args)};
    case 34: return (GuestSyscallResult){.value = kernel_pause(task)};
    case 35: return (GuestSyscallResult){.value = operate(task, host, GUEST_NANOSLEEP, args)};
    case 39: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETPID, args)};
    case 41: return (GuestSyscallResult){.value = operate(task, host, GUEST_SOCKET, args)};
    case 42: return (GuestSyscallResult){.value = operate(task, host, GUEST_CONNECT, args)};
    case 43: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCEPT4,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 44: return (GuestSyscallResult){.value = operate(task, host, GUEST_SENDTO, args)};
    case 45: return (GuestSyscallResult){.value = operate(task, host, GUEST_RECVFROM, args)};
    case 46: return (GuestSyscallResult){.value = operate(task, host, GUEST_SENDMSG, args)};
    case 47: return (GuestSyscallResult){.value = operate(task, host, GUEST_RECVMSG, args)};
    case 48: return (GuestSyscallResult){.value = operate(task, host, GUEST_SHUTDOWN, args)};
    case 49: return (GuestSyscallResult){.value = operate(task, host, GUEST_BIND, args)};
    case 50: return (GuestSyscallResult){.value = operate(task, host, GUEST_LISTEN, args)};
    case 51: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETSOCKNAME, args)};
    case 52: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETPEERNAME, args)};
    case 53: return (GuestSyscallResult){.value = operate(task, host, GUEST_SOCKETPAIR, args)};
    case 54: return (GuestSyscallResult){.value = operate(task, host, GUEST_SETSOCKOPT, args)};
    case 55: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETSOCKOPT, args)};
    case 56: return (GuestSyscallResult){.value = clone_syscall(task, host, GUEST_X86_64, args)};
    case 57: case 58:
        return (GuestSyscallResult){.value = clone_guest(task, host, kernel_clone_fork(call->number == 58),
                                                         KERNEL_TASK_PROCESS)};
    case 59: return (GuestSyscallResult){.value = operate(task, host, GUEST_EXECVE, args)};
    case 60: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_THREAD};
    case 61: return (GuestSyscallResult){.value = identity(task, host, GUEST_WAIT, args)};
    case 62: return (GuestSyscallResult){.value = kernel_kill(task, args[0], args[1])};
    case 63: return (GuestSyscallResult){.value = uname_guest(memory, (GuestAddress){args[0]}, "x86_64")};
    case 72: return (GuestSyscallResult){.value = fcntl_guest(task, host, GUEST_X86_64, args)};
    case 73: return (GuestSyscallResult){.value = operate(task, host, GUEST_FLOCK, args)};
    case 74: case 75: return (GuestSyscallResult){.value = operate(task, host, GUEST_FSYNC, args)};
    case 76: return (GuestSyscallResult){.value = operate(task, host, GUEST_TRUNCATE, args)};
    case 77: return (GuestSyscallResult){.value = operate(task, host, GUEST_FTRUNCATE, args)};
    case 78: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2], 1})}; // the old getdents
    case 79: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETCWD, args)};
    case 80: return (GuestSyscallResult){.value = operate(task, host, GUEST_CHDIR, args)};
    case 81: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHDIR, args)};
    case 82: return (GuestSyscallResult){.value = operate(task, host, GUEST_RENAMEAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1], 0})};
    case 83: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKDIRAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})};
    case 84: return (GuestSyscallResult){.value = operate(task, host, GUEST_UNLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], KERNEL_AT_REMOVEDIR})};
    case 86: return (GuestSyscallResult){.value = operate(task, host, GUEST_LINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1], 0})};
    case 87: return (GuestSyscallResult){.value = operate(task, host, GUEST_UNLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], 0})};
    case 88: return (GuestSyscallResult){.value = operate(task, host, GUEST_SYMLINKAT,
        (const uint64_t[6]){args[0], (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1]})};
    case 89: return (GuestSyscallResult){.value = operate(task, host, GUEST_READLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2]})};
    case 85: return (GuestSyscallResult){.value = operate(task, host, GUEST_OPENAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, args[1]})}; // creat
    case 90: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMODAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})}; // chmod
    case 91: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMOD, args)};
    case 92: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHOWNAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2], 0})}; // chown
    case 93: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHOWN, args)};
    case 94: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHOWNAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2], KERNEL_AT_SYMLINK_NOFOLLOW})}; // lchown
    case 95: return (GuestSyscallResult){.value = operate(task, host, GUEST_UMASK, args)};
    case 96: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETTIMEOFDAY, args)};
    case 97: { // getrlimit
        int64_t r = (uint32_t)args[0] == LINUX_RLIMIT_CORE ? core_limit(task, 0, args[1]) : -LINUX_ENOSYS;
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? get_limit(memory, (uint32_t)args[0], args[1]) : r};
    }
    case 98: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETRUSAGE, args)};
    case 160: { // setrlimit: RLIMIT_CORE is kept, the others ignored (prlimit_guest)
        const uint64_t limits[6] = {0, args[0], args[1], 0};
        return (GuestSyscallResult){.value = prlimit_guest(task, host, limits)};
    }
    case 102: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETUID)};
    case 104: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETGID)};
    case 105: return (GuestSyscallResult){.value = kernel_sys_setuid(task, args[0])};
    case 106: return (GuestSyscallResult){.value = kernel_sys_setgid(task, args[0])};
    case 107: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEUID)};
    case 108: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEGID)};
    case 109: return (GuestSyscallResult){.value = job_control(task, host, GUEST_SETPGID, args)};
    case 110: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETPPID, args)};
    case 111: return (GuestSyscallResult){.value = job_control(task, host, GUEST_GETPGID, (const uint64_t[6]){0})};
    case 112: return (GuestSyscallResult){.value = job_control(task, host, GUEST_SETSID, args)};
    case 113: return (GuestSyscallResult){.value = kernel_sys_setreuid(task, args[0], args[1])};
    case 114: return (GuestSyscallResult){.value = kernel_sys_setregid(task, args[0], args[1])};
    case 115: return (GuestSyscallResult){.value = kernel_sys_getgroups(task, args[0], args[1])};
    case 116: return (GuestSyscallResult){.value = kernel_sys_setgroups(task, args[0], args[1])};
    case 117: return (GuestSyscallResult){.value = kernel_sys_setresuid(task, args[0], args[1], args[2])};
    case 118: return (GuestSyscallResult){.value = kernel_sys_getresuid(task, args[0], args[1], args[2])};
    case 119: return (GuestSyscallResult){.value = kernel_sys_setresgid(task, args[0], args[1], args[2])};
    case 120: return (GuestSyscallResult){.value = kernel_sys_getresgid(task, args[0], args[1], args[2])};
    case 122: return (GuestSyscallResult){.value = kernel_sys_setfsuid(task, args[0])};
    case 123: return (GuestSyscallResult){.value = kernel_sys_setfsgid(task, args[0])};
    case 125: return (GuestSyscallResult){.value = kernel_sys_capget(task, args[0], args[1])};
    case 126: return (GuestSyscallResult){.value = kernel_sys_capset(task, args[0], args[1])};
    case 121: return (GuestSyscallResult){.value = job_control(task, host, GUEST_GETPGID, args)};
    case 124: return (GuestSyscallResult){.value = job_control(task, host, GUEST_GETSID, args)};
    case 127: return (GuestSyscallResult){.value = kernel_sigpending(task, args[0], args[1])};
    case 128: return (GuestSyscallResult){.value = kernel_sigtimedwait(task, args[0], args[1], args[2], args[3])};
    case 129: return (GuestSyscallResult){.value = kernel_rt_sigqueueinfo(task, args[0], args[1], args[2])};
    case 130: return (GuestSyscallResult){.value = kernel_sigsuspend(task, args[0], args[1])};
    case 131: return (GuestSyscallResult){.value = kernel_sigaltstack(task, args[0], args[1])};
    case 132: return (GuestSyscallResult){.value = operate(task, host, GUEST_UTIMENSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], 0, KERNEL_TIMES_UTIMBUF})}; // utime
    case 133: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKNODAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2]})};
    case 137: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATFS, args)};
    case 138: return (GuestSyscallResult){.value = operate(task, host, GUEST_FSTATFS, args)};
    case 157: return (GuestSyscallResult){.value = prctl_task(task, args)};
    // Scheduling, as on aarch64: one policy (SCHED_OTHER, nice 0), which the guest cannot change,
    // and every CPU it is shown.
    case 140: return (GuestSyscallResult){.value = 20}; // getpriority (nice 0)
    case 141: return (GuestSyscallResult){.value = 0}; // setpriority
    case 142: case 144: return (GuestSyscallResult){.value = 0}; // sched_setparam / sched_setscheduler
    case 143: return (GuestSyscallResult){.value = sched_getparam_guest(memory, args[1])};
    case 145: return (GuestSyscallResult){.value = 0}; // sched_getscheduler (SCHED_OTHER)
    case 146: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 99 : 0}; // sched_get_priority_max
    case 147: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 1 : 0};  // sched_get_priority_min
    case 203: return (GuestSyscallResult){.value = 0}; // sched_setaffinity
    case 204: return (GuestSyscallResult){.value = sched_getaffinity_guest(memory, args)};
    case 309: return (GuestSyscallResult){.value = getcpu_guest(memory, args)};
    case 99: return (GuestSyscallResult){.value = sysinfo_guest(memory, args[0])};
    case 275: return (GuestSyscallResult){.value = splice_guest(host, args[0], args[2])}; // splice
    case 276: return (GuestSyscallResult){.value = splice_guest(host, args[0], args[1])}; // tee
    case 158: return (GuestSyscallResult){.value = operate(task, host, GUEST_ARCH_PRCTL, args)};
    case 165: return (GuestSyscallResult){.value = operate(task, host, GUEST_MOUNT, args)};
    case 166: return (GuestSyscallResult){.value = operate(task, host, GUEST_UMOUNT, args)};
    case 188: case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197:
    case 198: case 199:
        return (GuestSyscallResult){.value = xattr(task, host, call->number - 188, args)};
    case 161: return (GuestSyscallResult){.value = chroot_guest(memory, args[0])};
    case 186: return (GuestSyscallResult){.value = identity(task, host, GUEST_GETTID, args)};
    case 200: return (GuestSyscallResult){.value = kernel_tkill(task, args[0], args[1])};
    case 201: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIME, args)};
    case 202: return (GuestSyscallResult){.value = futex_guest(task, host, args)};
    case 213:
        if (!host->events || !host->events->create) return (GuestSyscallResult){.value = -LINUX_ENOSYS};
        if ((int)(uint32_t)args[0] <= 0) return (GuestSyscallResult){.value = -LINUX_EINVAL};
        return (GuestSyscallResult){.value = host->events->create(0)};
    case 217: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 218: return (GuestSyscallResult){.value = identity(task, host, GUEST_SET_TID_ADDRESS, args)};
    case 247: return (GuestSyscallResult){.value = waitid_guest(task, args)};
    case 228: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_GETTIME, args)};
    case 229: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_GETRES, args)};
    case 230: return (GuestSyscallResult){.value = operate(task, host, GUEST_CLOCK_NANOSLEEP, args)};
    case 231: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_PROCESS};
    case 232: return (GuestSyscallResult){.value = epoll_wait_guest(task, host, args, 4, 0)};
    case 233: return (GuestSyscallResult){.value = epoll_control(task, host, args, 4)};
    case 234: return (GuestSyscallResult){.value = kernel_tgkill(task, args[0], args[1], args[2])};
    case 235: return (GuestSyscallResult){.value = operate(task, host, GUEST_UTIMENSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], 0, KERNEL_TIMES_TIMEVAL})}; // utimes
    case 253: return (GuestSyscallResult){.value = inotify_init_guest(host, 0)};
    case 254: return (GuestSyscallResult){.value = inotify_add_watch_guest(host, (int)(uint32_t)args[0])};
    case 255: return (GuestSyscallResult){.value = inotify_rm_watch_guest(host, (int)(uint32_t)args[0])};
    case 257: return (GuestSyscallResult){.value = operate(task, host, GUEST_OPENAT,
        (const uint64_t[6]){args[0], args[1], kernel_open_flags_from_x86_64(args[2]), args[3]})};
    case 258: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKDIRAT, args)};
    case 259: return (GuestSyscallResult){.value = operate(task, host, GUEST_MKNODAT, args)};
    case 260: return (GuestSyscallResult){.value = 0}; // fchownat no-op
    case 261: return (GuestSyscallResult){.value = operate(task, host, GUEST_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], 0, KERNEL_TIMES_TIMEVAL})}; // futimesat
    case 262: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATAT, args)};
    case 263: return (GuestSyscallResult){.value = operate(task, host, GUEST_UNLINKAT, args)};
    case 264: return (GuestSyscallResult){.value = operate(task, host, GUEST_RENAMEAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], 0})};
    case 265: return (GuestSyscallResult){.value = operate(task, host, GUEST_LINKAT, args)};
    case 266: return (GuestSyscallResult){.value = operate(task, host, GUEST_SYMLINKAT, args)};
    case 267: return (GuestSyscallResult){.value = operate(task, host, GUEST_READLINKAT, args)};
    case 268: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMODAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 269: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCESSAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 270: return (GuestSyscallResult){.value = pselect_guest(task, host, args)};
    case 271: return (GuestSyscallResult){.value = poll_guest(task, host, args, 1)};
    case 273: return (GuestSyscallResult){.value = robust_list(task, host, GUEST_SET_ROBUST_LIST, args)};
    case 274: return (GuestSyscallResult){.value = robust_list(task, host, GUEST_GET_ROBUST_LIST, args)};
    case 280: return (GuestSyscallResult){.value = operate(task, host, GUEST_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], KERNEL_TIMES_TIMESPEC})};
    case 281: return (GuestSyscallResult){.value = epoll_wait_guest(task, host, args, 4, 1)};
    case 282: return (GuestSyscallResult){.value = signalfd_guest(task, host, args, 0)};
    case 283: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_CREATE, args)};
    case 284: return (GuestSyscallResult){.value = host->events && host->events->counter
        ? host->events->counter((uint32_t)args[0], 0) : -LINUX_ENOSYS};
    case 285: return (GuestSyscallResult){.value = operate(task, host, GUEST_FALLOCATE, args)};
    case 286: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_SET, args)};
    case 287: return (GuestSyscallResult){.value = operate(task, host, GUEST_TIMERFD_GET, args)};
    case 288: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCEPT4, args)};
    case 289: return (GuestSyscallResult){.value = signalfd_guest(task, host, args, 1)};
    case 290: return (GuestSyscallResult){.value = host->events && host->events->counter
        ? host->events->counter((uint32_t)args[0], (uint32_t)args[1]) : -LINUX_ENOSYS};
    case 291: return (GuestSyscallResult){.value = host->events && host->events->create
        ? host->events->create((uint32_t)args[0]) : -LINUX_ENOSYS};
    case 292: return (GuestSyscallResult){.value = dup3_guest(host->files, args)};
    case 293: return (GuestSyscallResult){.value = operate(task, host, GUEST_PIPE, args)};
    case 294: return (GuestSyscallResult){.value = inotify_init_guest(host, (uint32_t)args[0])};
    case 295: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 0, 0)};
    case 296: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 1, 0)};
    case 297: return (GuestSyscallResult){.value = kernel_rt_tgsigqueueinfo(task, args[0], args[1], args[2], args[3])};
    case 302: return (GuestSyscallResult){.value = prlimit_guest(task, host, args)};
    case 316: return (GuestSyscallResult){.value = operate(task, host, GUEST_RENAMEAT, args)};
    case 318: return (GuestSyscallResult){.value = operate(task, host, GUEST_GETRANDOM, args)};
    case 319: return (GuestSyscallResult){.value = operate(task, host, GUEST_MEMFD_CREATE, args)};
    case 327: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 0, 1)};
    case 328: return (GuestSyscallResult){.value = io_vectors_at(task, host, args, 1, 1)};
    case 332: return (GuestSyscallResult){.value = operate(task, host, GUEST_STATX, args)};
    case 439: return (GuestSyscallResult){.value = operate(task, host, GUEST_ACCESSAT, args)};
    case 452: return (GuestSyscallResult){.value = operate(task, host, GUEST_FCHMODAT, args)};
    // Explicitly unsupported modern syscalls with safe libc fallbacks:
    case 324: // membarrier
    case 334: // rseq
    case 425: // io_uring_setup
    case 435: // clone3
    case 437: // openat2
    default:
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}

typedef GuestSyscallResult (*Dispatch)(KernelTask *task, const GuestHost *host, const GuestSyscall *call);

// A transfer on a descriptor that found it not ready (EAGAIN, or a connect under way): the file's
// readiness ended, which epoll's edge-triggered watches of host files count on
// (guest_file_note_drained).
static void note_drained(const GuestHost *host, GuestMachine machine, const GuestSyscall *call) {
    static const char *const reading[] = {"read", "readv", "recvfrom", "recvmsg", "recvmmsg", "accept", "accept4"};
    static const char *const writing[] = {"write", "writev", "sendto", "sendmsg", "sendmmsg", "connect"};
    if (!host->files) return;
    const char *name = linux_syscall_name(machine, call->number, NULL);
    int direction = -1;
    for (size_t i = 0; direction < 0 && i < sizeof(reading) / sizeof(reading[0]); ++i)
        if (!strcmp(name, reading[i])) direction = 0;
    for (size_t i = 0; direction < 0 && i < sizeof(writing) / sizeof(writing[0]); ++i)
        if (!strcmp(name, writing[i])) direction = 1;
    if (direction < 0) return;
    GuestFileDescription *file = guest_fd_file(host->files, (int)(uint32_t)call->args[0]);
    if (file) guest_file_note_drained(file, direction);
}

// Runs a system call under the locks its entry in core/syscall_table.c names, and returns with
// them held: the host ends the call (kernel_syscall_exit) and then lets go of them
// (kernel_lock_release). A number the table does not list fails with ENOSYS under no lock. A
// thread that another thread's execve ends (KernelTask.exiting) ends instead of running the call
// or returning from it.
static GuestSyscallResult run_syscall(KernelTask *task, const GuestHost *host, const GuestSyscall *call,
                                      GuestMachine machine, Dispatch dispatch) {
    task->regs = call->regs;
    kernel_current = task;
    KernelProcess *process = task->process;
    KernelSyscallInfo info = kernel_syscall_info(machine, call->number);
    if (!(info.flags & KSYS_LISTED)) return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    KernelLockClass cls = (info.flags & KSYS_ENDS_VFORK) && kernel_vfork_active(process)
                              ? KSYS_LOCK_ALL : (KernelLockClass)info.lock;
    kernel_lock_acquire(task, cls);
    GuestSyscallResult result = task->exiting ? (GuestSyscallResult){0} : dispatch(task, host, call);
    if (task->exiting && result.exited != GUEST_EXIT_PROCESS)
        result = (GuestSyscallResult){.value = 0, .exited = GUEST_EXIT_THREAD};
    if (result.value == -LINUX_EAGAIN || result.value == -LINUX_EINPROGRESS) note_drained(host, machine, call);
    // exit_group: the robust futexes of all its threads go before the host ends them together.
    if (result.exited == GUEST_EXIT_PROCESS) kernel_process_robust_exit(process);
    return result;
}

GuestSyscallResult linux_aarch64_syscall(KernelTask *task, const GuestHost *host, const GuestSyscall *call) {
    return trace_return(GUEST_AARCH64, call, run_syscall(task, host, call, GUEST_AARCH64, dispatch_aarch64));
}

GuestSyscallResult linux_x86_64_syscall(KernelTask *task, const GuestHost *host, const GuestSyscall *call) {
    return trace_return(GUEST_X86_64, call, run_syscall(task, host, call, GUEST_X86_64, dispatch_x86_64));
}
