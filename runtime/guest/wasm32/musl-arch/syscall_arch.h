#ifndef _VMIA_MUSL_SYSCALL_ARCH_H
#define _VMIA_MUSL_SYSCALL_ARCH_H

#define __SYSCALL_LL_E(x) \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[0], \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[1]
#define __SYSCALL_LL_O(x) __SYSCALL_LL_E((x))

extern long __vmia_musl_syscall(long n, long a0, long a1, long a2, long a3, long a4, long a5);
extern long __vmia_musl_syscall_noblock(long n, long a0, long a1, long a2, long a3, long a4, long a5);

/* Strictly non-blocking Linux AArch64 / asm-generic syscalls (memory management, metadata,
 * clocks, process IDs, signal masks). Routing these through __vmia_musl_syscall_noblock keeps
 * malloc/free/operator new/std::vector/clock_gettime/stat 100% untainted by Asyncify! */
static inline int __vmia_is_noblock_nr(long n) {
    switch (n) {
        case 17:  /* getcwd */
        case 23:  /* dup */
        case 24:  /* dup3 */
        case 25:  /* fcntl */
        case 34:  /* mkdirat */
        case 35:  /* unlinkat */
        case 38:  /* renameat */
        case 43:  /* statfs */
        case 44:  /* fstatfs */
        case 45:  /* truncate */
        case 46:  /* ftruncate */
        case 48:  /* faccessat */
        case 56:  /* openat */
        case 57:  /* close */
        case 62:  /* lseek */
        case 78:  /* readlinkat */
        case 79:  /* newfstatat */
        case 80:  /* fstat */
        case 96:  /* set_tid_address */
        case 113: /* clock_gettime */
        case 114: /* clock_getres */
        case 132: /* sigaltstack */
        case 134: /* rt_sigaction */
        case 135: /* rt_sigprocmask */
        case 153: /* times */
        case 160: /* uname */
        case 165: /* getrusage */
        case 169: /* gettimeofday */
        case 172: /* getpid */
        case 173: /* getppid */
        case 174: /* getuid */
        case 175: /* geteuid */
        case 176: /* getgid */
        case 177: /* getegid */
        case 178: /* gettid */
        case 179: /* sysinfo */
        case 214: /* brk */
        case 215: /* munmap */
        case 216: /* mremap */
        case 222: /* mmap */
        case 226: /* mprotect */
        case 227: /* msync */
        case 233: /* madvise */
        case 278: /* getrandom */
        case 291: /* statx */
            return 1;
        default:
            return 0;
    }
}

static inline long __vmia_dispatch_syscall(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    if (__builtin_constant_p(n) && __vmia_is_noblock_nr(n)) {
        return __vmia_musl_syscall_noblock(n, a0, a1, a2, a3, a4, a5);
    }
    return __vmia_musl_syscall(n, a0, a1, a2, a3, a4, a5);
}

static inline long __syscall0(long n) {
    return __vmia_dispatch_syscall(n, 0, 0, 0, 0, 0, 0);
}
static inline long __syscall1(long n, long a) {
    return __vmia_dispatch_syscall(n, a, 0, 0, 0, 0, 0);
}
static inline long __syscall2(long n, long a, long b) {
    return __vmia_dispatch_syscall(n, a, b, 0, 0, 0, 0);
}
static inline long __syscall3(long n, long a, long b, long c) {
    return __vmia_dispatch_syscall(n, a, b, c, 0, 0, 0);
}
static inline long __syscall4(long n, long a, long b, long c, long d) {
    return __vmia_dispatch_syscall(n, a, b, c, d, 0, 0);
}
static inline long __syscall5(long n, long a, long b, long c, long d, long e) {
    return __vmia_dispatch_syscall(n, a, b, c, d, e, 0);
}
static inline long __syscall6(long n, long a, long b, long c, long d, long e, long f) {
    return __vmia_dispatch_syscall(n, a, b, c, d, e, f);
}

#define IPC_64 0

#endif
