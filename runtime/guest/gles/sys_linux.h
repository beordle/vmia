#ifndef ELF_RUNTIME_GUEST_GLES_SYS_LINUX_H
#define ELF_RUNTIME_GUEST_GLES_SYS_LINUX_H

// Bare Linux syscall wrappers for guest/gles (no libc dependency, works on musl and glibc).

#include <stddef.h>
#include <stdint.h>

#if defined(__x86_64__)
static inline long gles_sys6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    long ret;
    register long r10 __asm__("r10") = a3;
    register long r8 __asm__("r8") = a4;
    register long r9 __asm__("r9") = a5;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}
enum {
    SYS_READ = 0,
    SYS_WRITE = 1,
    SYS_CLOSE = 3,
    SYS_MMAP = 9,
    SYS_MUNMAP = 11,
    SYS_IOCTL = 16,
    SYS_SOCKET = 41,
    SYS_CONNECT = 42,
    SYS_SENDMSG = 46,
    SYS_GETTID = 186,
    SYS_OPENAT = 257,
};
#elif defined(__aarch64__)
static inline long gles_sys6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}
enum {
    SYS_IOCTL = 29,
    SYS_OPENAT = 56,
    SYS_CLOSE = 57,
    SYS_READ = 63,
    SYS_WRITE = 64,
    SYS_GETTID = 178,
    SYS_SOCKET = 198,
    SYS_CONNECT = 203,
    SYS_SENDMSG = 211,
    SYS_MUNMAP = 215,
    SYS_MMAP = 222,
};
#elif defined(__wasm32__)
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
extern void *mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
extern int munmap(void *addr, size_t len);
static inline long gles_sys6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    return (long)vmia_syscall((int64_t)nr, (int64_t)a0, (int64_t)a1, (int64_t)a2, (int64_t)a3, (int64_t)a4, (int64_t)a5);
}
enum {
    SYS_IOCTL = 29,
    SYS_OPENAT = 56,
    SYS_CLOSE = 57,
    SYS_READ = 63,
    SYS_WRITE = 64,
    SYS_GETTID = 178,
    SYS_SOCKET = 198,
    SYS_CONNECT = 203,
    SYS_SENDMSG = 211,
    SYS_MUNMAP = 215,
    SYS_MMAP = 222,
};
#else
#error "unsupported guest architecture"
#endif

enum {
    GLES_AT_FDCWD = -100,
    GLES_O_RDWR = 2,
    GLES_O_CLOEXEC = 02000000,
    GLES_PROT_READ = 1,
    GLES_PROT_WRITE = 2,
    GLES_MAP_SHARED = 1,
    GLES_MAP_PRIVATE = 2,
    GLES_MAP_ANONYMOUS = 0x20,
};

static inline int sys_open_rw(const char *path) {
    return (int)gles_sys6(SYS_OPENAT, GLES_AT_FDCWD, (long)path, GLES_O_RDWR | GLES_O_CLOEXEC, 0, 0, 0);
}
static inline int sys_close(int fd) { return (int)gles_sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0); }
static inline long sys_ioctl(int fd, unsigned long req, void *arg) {
    return gles_sys6(SYS_IOCTL, fd, (long)req, (long)arg, 0, 0, 0);
}
static inline void *sys_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
#if defined(__wasm32__)
    void *p = mmap(addr, len, prot, flags, fd, off);
    return (p == (void *)-1) ? NULL : p;
#else
    long r = gles_sys6(SYS_MMAP, (long)addr, (long)len, prot, flags, fd, (long)off);
    if (r < 0 && r > -4096) return NULL;
    return (void *)r;
#endif
}
static inline int sys_munmap(void *addr, size_t len) {
#if defined(__wasm32__)
    return munmap(addr, len);
#else
    return (int)gles_sys6(SYS_MUNMAP, (long)addr, (long)len, 0, 0, 0, 0);
#endif
}
static inline long sys_gettid(void) { return gles_sys6(SYS_GETTID, 0, 0, 0, 0, 0, 0); }
static inline int sys_socket(int domain, int type, int proto) {
    return (int)gles_sys6(SYS_SOCKET, domain, type, proto, 0, 0, 0);
}
static inline int sys_connect(int fd, const void *addr, size_t len) {
    return (int)gles_sys6(SYS_CONNECT, fd, (long)addr, (long)len, 0, 0, 0);
}
static inline long sys_read(int fd, void *buf, size_t len) {
    return gles_sys6(SYS_READ, fd, (long)buf, (long)len, 0, 0, 0);
}
static inline long sys_write(int fd, const void *buf, size_t len) {
    return gles_sys6(SYS_WRITE, fd, (long)buf, (long)len, 0, 0, 0);
}
static inline long sys_sendmsg(int fd, const void *msg, int flags) {
    return gles_sys6(SYS_SENDMSG, fd, (long)msg, flags, 0, 0, 0);
}

static inline void gles_memcpy(void *dst, const void *src, size_t n) {
#if defined(__x86_64__)
    // Translates directly to WASM bulk-memory `memory.copy` in VMIA's x86_64 lifter (~100x faster than byte loop).
    void *d = dst;
    const void *s = src;
    size_t c = n;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(c) : : "memory");
#else
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n >= 8 && (((uintptr_t)d | (uintptr_t)s) & 7u) == 0) {
        *(uint64_t *)d = *(const uint64_t *)s;
        d += 8; s += 8; n -= 8;
    }
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
#endif
}
static inline void gles_memset(void *dst, int v, size_t n) {
#if defined(__x86_64__)
    // Translates directly to WASM bulk-memory `memory.fill` in VMIA's x86_64 lifter.
    void *d = dst;
    size_t c = n;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(c) : "a"((unsigned char)v) : "memory");
#else
    unsigned char *d = dst;
    for (size_t i = 0; i < n; ++i) d[i] = (unsigned char)v;
#endif
}
static inline size_t gles_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}
static inline int gles_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) ++a, ++b;
    return *a == 0 && *b == 0;
}

#endif
