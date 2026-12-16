#ifndef _VMIA_MUSL_SYSCALL_ARCH_H
#define _VMIA_MUSL_SYSCALL_ARCH_H

#define __SYSCALL_LL_E(x) \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[0], \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[1]
#define __SYSCALL_LL_O(x) __SYSCALL_LL_E((x))

extern long __vmia_musl_syscall(long n, long a0, long a1, long a2, long a3, long a4, long a5);

static inline long __syscall0(long n) {
    return __vmia_musl_syscall(n, 0, 0, 0, 0, 0, 0);
}
static inline long __syscall1(long n, long a) {
    return __vmia_musl_syscall(n, a, 0, 0, 0, 0, 0);
}
static inline long __syscall2(long n, long a, long b) {
    return __vmia_musl_syscall(n, a, b, 0, 0, 0, 0);
}
static inline long __syscall3(long n, long a, long b, long c) {
    return __vmia_musl_syscall(n, a, b, c, 0, 0, 0);
}
static inline long __syscall4(long n, long a, long b, long c, long d) {
    return __vmia_musl_syscall(n, a, b, c, d, 0, 0);
}
static inline long __syscall5(long n, long a, long b, long c, long d, long e) {
    return __vmia_musl_syscall(n, a, b, c, d, e, 0);
}
static inline long __syscall6(long n, long a, long b, long c, long d, long e, long f) {
    return __vmia_musl_syscall(n, a, b, c, d, e, f);
}

#define IPC_64 0

#endif
