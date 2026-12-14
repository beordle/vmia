#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#include "include/sys/types.h"
#include "include/sys/stat.h"
#include "include/sys/wait.h"
#include "include/sys/utsname.h"
#include "include/sys/time.h"
#include "include/sys/times.h"
#include "include/sys/resource.h"
#include "include/errno.h"
#include "include/fcntl.h"
#include "include/unistd.h"
#include "include/time.h"
#include "include/utime.h"
#include "include/ctype.h"
#include "include/string.h"
#include "include/stdlib.h"
#include "include/stdio.h"
#include "include/dirent.h"
#include "include/signal.h"
#include "include/setjmp.h"
#include "include/sys/socket.h"
#include "include/sys/un.h"
#include "include/sys/mman.h"
#include "include/sys/ioctl.h"
#include "include/sys/epoll.h"
#include "include/poll.h"

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

// Linux asm-generic / aarch64 syscall numbers (shared with VMIA core/ via GUEST_AARCH64).
enum {
    NR_GETCWD = 17,
    NR_EPOLL_CREATE1 = 20,
    NR_EPOLL_CTL = 21,
    NR_EPOLL_PWAIT = 22,
    NR_DUP = 23,
    NR_DUP3 = 24,
    NR_FCNTL = 25,
    NR_IOCTL = 29,
    NR_MKDIRAT = 34,
    NR_UNLINKAT = 35,
    NR_RENAMEAT = 38,
    NR_FTRUNCATE = 46,
    NR_FACCESSAT = 48,
    NR_CHDIR = 49,
    NR_OPENAT = 56,
    NR_CLOSE = 57,
    NR_PIPE2 = 59,
    NR_GETDENTS64 = 61,
    NR_LSEEK = 62,
    NR_READ = 63,
    NR_WRITE = 64,
    NR_PREAD64 = 67,
    NR_PWRITE64 = 68,
    NR_PPOLL = 73,
    NR_NEWFSTATAT = 79,
    NR_FSTAT = 80,
    NR_EXIT_GROUP = 94,
    NR_NANOSLEEP = 101,
    NR_CLOCK_GETTIME = 113,
    NR_SCHED_YIELD = 124,
    NR_UNAME = 160,
    NR_GETPID = 172,
    NR_SOCKET = 198,
    NR_CONNECT = 203,
    NR_SENDMSG = 211,
    NR_RECVMSG = 212,
    NR_CLONE = 220,
    NR_WAIT4 = 260,
    NR_MEMFD_CREATE = 279,
};

#undef errno
int errno = 0;
int *__vmia_errno_location(void) { return &errno; }
// Satisfy musl's environ.o / getenv.o when linked against libvmia_musl_pure.a
void __wasilibc_initialize_environ(void) {}
void __wasilibc_ensure_environ(void) {}

static int linux_errno_to_guest(int e) {
    switch (e) {
        case 1:  return EPERM;
        case 2:  return ENOENT;
        case 3:  return ESRCH;
        case 4:  return EINTR;
        case 5:  return EIO;
        case 9:  return EBADF;
        case 10: return ECHILD;
        case 11: return EAGAIN;
        case 12: return ENOMEM;
        case 13: return EACCES;
        case 14: return EFAULT;
        case 17: return EEXIST;
        case 18: return EXDEV;
        case 20: return ENOTDIR;
        case 21: return EISDIR;
        case 22: return EINVAL;
        case 24: return EMFILE;
        case 28: return ENOSPC;
        case 30: return EROFS;
        case 32: return EPIPE;
        case 34: return ERANGE;
        case 36: return ENAMETOOLONG;
        case 38: return ENOSYS;
        case 39: return ENOTEMPTY;
        case 40: return ELOOP;
        case 71: return EPROTO;
        case 104: return ECONNRESET;
        default: return e;
    }
}

static int64_t sys_ret(int64_t r) {
    if (r < 0 && r > -4096) {
        errno = linux_errno_to_guest((int)(-r));
        return -1;
    }
    return r;
}

// ---- Memory & String ----------------------------------------------------------------------------
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (unsigned char)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n; ++i) if (p[i] == (unsigned char)c) return (void *)(p + i);
    return NULL;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) ++n; return n; }
size_t strnlen(const char *s, size_t max) { size_t n = 0; while (n < max && s[n]) ++n; return n; }
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}
char *strcpy(char *dst, const char *src) { char *r = dst; while ((*dst++ = *src++)) {} return r; }
char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; ++i) dst[i] = src[i];
    for (; i < n; ++i) dst[i] = '\0';
    return dst;
}
char *strchr(const char *s, int c) {
    for (;; ++s) { if (*s == (char)c) return (char *)s; if (!*s) return NULL; }
}
char *strrchr(const char *s, int c) {
    const char *last = NULL;
    for (;; ++s) { if (*s == (char)c) last = s; if (!*s) return (char *)last; }
}
char *strstr(const char *h, const char *n) {
    if (!*n) return (char *)h;
    size_t nl = strlen(n);
    for (; *h; ++h) if (*h == *n && strncmp(h, n, nl) == 0) return (char *)h;
    return NULL;
}
char *strerror(int errnum) { (void)errnum; return "error"; }

// ---- Allocator (free-list over WASM memory.grow) ------------------------------------------------
typedef struct Block {
    size_t size;
    int free;
    struct Block *next;
    size_t _pad;
} Block;

static Block *g_heap_head = NULL;
static uintptr_t g_brk = 0;
static uintptr_t g_brk_end = 0;

static void *sbrk_wasm(size_t need) {
    need = (need + 15u) & ~(size_t)15u;
    if (!g_brk) {
        size_t pages = (need + 65535u) >> 16;
        if (pages < 4) pages = 4;
        long prev = __builtin_wasm_memory_grow(0, pages);
        if (prev < 0) return NULL;
        g_brk = (uintptr_t)prev << 16;
        g_brk_end = g_brk + (pages << 16);
    }
    if (g_brk + need > g_brk_end) {
        size_t extra = ((g_brk + need - g_brk_end) + 65535u) >> 16;
        if (extra < 4) extra = 4;
        long prev = __builtin_wasm_memory_grow(0, extra);
        if (prev < 0) return NULL;
        uintptr_t base = (uintptr_t)prev << 16;
        if (base == g_brk_end) {
            g_brk_end += (extra << 16);
        } else {
            g_brk = base;
            g_brk_end = base + (extra << 16);
        }
    }
    void *p = (void *)g_brk;
    g_brk += need;
    return p;
}

void *malloc(size_t size) {
    if (!size) size = 16;
    size = (size + 15u) & ~(size_t)15u;
    for (Block *b = g_heap_head; b; b = b->next) {
        if (b->free && b->size >= size) {
            b->free = 0;
            return (void *)(b + 1);
        }
    }
    Block *b = (Block *)sbrk_wasm(sizeof(Block) + size);
    if (!b) return NULL;
    b->size = size;
    b->free = 0;
    b->next = g_heap_head;
    g_heap_head = b;
    return (void *)(b + 1);
}

void *calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void free(void *ptr) {
    if (!ptr) return;
    Block *b = ((Block *)ptr) - 1;
    b->free = 1;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (!size) { free(ptr); return NULL; }
    Block *b = ((Block *)ptr) - 1;
    if (b->size >= size) return ptr;
    void *n = malloc(size);
    if (!n) return NULL;
    memcpy(n, ptr, b->size);
    b->free = 1;
    return n;
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment <= 16) return malloc(size);
    // Allocate extra space; note free() on over-aligned pointers is rarely needed in libc++abi fallback.
    void *raw = malloc(size + alignment);
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + (alignment - 1)) & ~(uintptr_t)(alignment - 1);
    return (void *)p;
}

int posix_memalign(void **memptr, size_t alignment, size_t size) {
    void *p = aligned_alloc(alignment, size);
    if (!p) return ENOMEM;
    *memptr = p;
    return 0;
}

// musl internal allocator aliases (referenced by atexit.o, etc. in libvmia_musl_pure.a).
void *__libc_malloc(size_t n) { return malloc(n); }
void *__libc_calloc(size_t m, size_t n) { return calloc(m, n); }
void *__libc_realloc(void *p, size_t n) { return realloc(p, n); }
void __libc_free(void *p) { free(p); }

int abs(int x) { return x < 0 ? -x : x; }
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
__attribute__((weak)) unsigned long long strtoull(const char *s, char **endptr, int base) {
    while (isspace((unsigned char)*s)) ++s;
    int neg = 0;
    if (*s == '-') { neg = 1; ++s; } else if (*s == '+') ++s;
    if (!base) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0') base = 8;
        else base = 10;
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    unsigned long long v = 0;
    while (*s) {
        int d = isdigit((unsigned char)*s) ? (*s - '0')
              : (*s >= 'a' && *s <= 'z') ? (*s - 'a' + 10)
              : (*s >= 'A' && *s <= 'Z') ? (*s - 'A' + 10) : 99;
        if (d >= base) break;
        v = v * (unsigned long long)base + (unsigned long long)d;
        ++s;
    }
    if (endptr) *endptr = (char *)s;
    return neg ? (0ULL - v) : v;
}
__attribute__((weak)) long long strtoll(const char *s, char **endptr, int base) {
    return (long long)strtoull(s, endptr, base);
}
__attribute__((weak)) long strtol(const char *s, char **endptr, int base) {
    return (long)strtoll(s, endptr, base);
}
__attribute__((weak)) unsigned long strtoul(const char *s, char **endptr, int base) {
    return (unsigned long)strtoull(s, endptr, base);
}

static void swap_bytes(unsigned char *a, unsigned char *b, size_t sz) {
    for (size_t i = 0; i < sz; ++i) { unsigned char t = a[i]; a[i] = b[i]; b[i] = t; }
}
void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)) {
    unsigned char *arr = (unsigned char *)base;
    if (nmemb < 2) return;
    for (size_t gap = nmemb / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < nmemb; ++i) {
            for (size_t j = i; j >= gap && compar(arr + (j - gap) * size, arr + j * size) > 0; j -= gap) {
                swap_bytes(arr + (j - gap) * size, arr + j * size, size);
            }
        }
    }
}

// ---- POSIX syscalls over vmia.syscall -----------------------------------------------------------
int openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, unsigned); va_end(ap);
    }
    return (int)sys_ret(vmia_syscall(NR_OPENAT, dirfd, (int64_t)(uintptr_t)path, flags, mode, 0, 0));
}
int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, unsigned); va_end(ap);
    }
    return (int)sys_ret(vmia_syscall(NR_OPENAT, AT_FDCWD, (int64_t)(uintptr_t)path, flags, mode, 0, 0));
}
ssize_t read(int fd, void *buf, size_t count) {
    return (ssize_t)sys_ret(vmia_syscall(NR_READ, fd, (int64_t)(uintptr_t)buf, (int64_t)count, 0, 0, 0));
}
ssize_t write(int fd, const void *buf, size_t count) {
    return (ssize_t)sys_ret(vmia_syscall(NR_WRITE, fd, (int64_t)(uintptr_t)buf, (int64_t)count, 0, 0, 0));
}
ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
    return (ssize_t)sys_ret(vmia_syscall(NR_PREAD64, fd, (int64_t)(uintptr_t)buf, (int64_t)count, offset, 0, 0));
}
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
    return (ssize_t)sys_ret(vmia_syscall(NR_PWRITE64, fd, (int64_t)(uintptr_t)buf, (int64_t)count, offset, 0, 0));
}
int ftruncate(int fd, off_t length) {
    return (int)sys_ret(vmia_syscall(NR_FTRUNCATE, fd, length, 0, 0, 0, 0));
}
int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int64_t arg = va_arg(ap, intptr_t);
    va_end(ap);
    return (int)sys_ret(vmia_syscall(NR_FCNTL, fd, cmd, arg, 0, 0, 0));
}
int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    uintptr_t arg = va_arg(ap, uintptr_t);
    va_end(ap);
    return (int)sys_ret(vmia_syscall(NR_IOCTL, fd, (int64_t)request, (int64_t)arg, 0, 0, 0));
}
int memfd_create(const char *name, unsigned int flags) {
    return (int)sys_ret(vmia_syscall(NR_MEMFD_CREATE, (int64_t)(uintptr_t)name, flags, 0, 0, 0, 0));
}

// ---- Shared memfd mmap emulation for wl_shm / Wayland clients -----------------------------------
typedef struct {
    void *addr;
    size_t len;
    int fd;
    off_t offset;
} vmia_shm_map_t;

static vmia_shm_map_t g_shm_maps[32];

static void vmia_flush_shm_maps(void) {
    for (size_t i = 0; i < 32; ++i) {
        if (g_shm_maps[i].addr && g_shm_maps[i].fd >= 0) {
            (void)pwrite(g_shm_maps[i].fd, g_shm_maps[i].addr, g_shm_maps[i].len, g_shm_maps[i].offset);
        }
    }
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    (void)addr; (void)prot;
    if (!length) { errno = EINVAL; return MAP_FAILED; }
    void *buf = malloc(length);
    if (!buf) { errno = ENOMEM; return MAP_FAILED; }
    if ((flags & MAP_ANONYMOUS) || fd < 0) {
        memset(buf, 0, length);
        return buf;
    }
    ssize_t n = pread(fd, buf, length, offset);
    if (n >= 0 && (size_t)n < length) memset((unsigned char *)buf + n, 0, length - (size_t)n);
    if (flags & MAP_SHARED) {
        for (size_t i = 0; i < 32; ++i) {
            if (!g_shm_maps[i].addr) {
                g_shm_maps[i].addr = buf;
                g_shm_maps[i].len = length;
                g_shm_maps[i].fd = dup(fd);
                g_shm_maps[i].offset = offset;
                break;
            }
        }
    }
    return buf;
}

int munmap(void *addr, size_t length) {
    (void)length;
    if (!addr || addr == MAP_FAILED) return 0;
    for (size_t i = 0; i < 32; ++i) {
        if (g_shm_maps[i].addr == addr) {
            if (g_shm_maps[i].fd >= 0) {
                (void)pwrite(g_shm_maps[i].fd, g_shm_maps[i].addr, g_shm_maps[i].len, g_shm_maps[i].offset);
                close(g_shm_maps[i].fd);
            }
            g_shm_maps[i].addr = NULL;
            g_shm_maps[i].fd = -1;
            break;
        }
    }
    free(addr);
    return 0;
}

void *mremap(void *old_address, size_t old_size, size_t new_size, int flags, ...) {
    (void)old_size; (void)flags;
    void *p = realloc(old_address, new_size);
    return p ? p : MAP_FAILED;
}
int msync(void *addr, size_t length, int flags) {
    (void)addr; (void)length; (void)flags;
    vmia_flush_shm_maps();
    return 0;
}

// ---- Sockets (AF_UNIX / Wayland SCM_RIGHTS) & poll ----------------------------------------------
typedef struct {
    uint64_t iov_base;
    uint64_t iov_len;
} vmia_linux_iovec64_t;

typedef struct {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    uint32_t _pad1;
} vmia_linux_msghdr64_t;

int socket(int domain, int type, int protocol) {
    return (int)sys_ret(vmia_syscall(NR_SOCKET, domain, type, protocol, 0, 0, 0));
}

int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    return (int)sys_ret(vmia_syscall(NR_CONNECT, sockfd, (int64_t)(uintptr_t)addr, addrlen, 0, 0, 0));
}
int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen) {
    return (int)sys_ret(vmia_syscall(202, sockfd, (int64_t)(uintptr_t)addr, (int64_t)(uintptr_t)addrlen, 0, 0, 0));
}
int getsockopt(int sockfd, int level, int optname, void *optval, socklen_t *optlen) {
    return (int)sys_ret(vmia_syscall(209, sockfd, level, optname, (int64_t)(uintptr_t)optval, (int64_t)(uintptr_t)optlen, 0));
}

ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags) {
    if (!msg) { errno = EFAULT; return -1; }
    // Flush any MAP_SHARED memfd buffers (e.g. wl_shm pixel pools) before committing to Wayland.
    vmia_flush_shm_maps();
    vmia_linux_iovec64_t iov64[16];
    int n = msg->msg_iovlen;
    if (n < 0 || n > 16) { errno = EINVAL; return -1; }
    for (int i = 0; i < n; ++i) {
        iov64[i].iov_base = (uint64_t)(uintptr_t)msg->msg_iov[i].iov_base;
        iov64[i].iov_len = (uint64_t)msg->msg_iov[i].iov_len;
    }
    vmia_linux_msghdr64_t mh64 = {
        .msg_name = (uint64_t)(uintptr_t)msg->msg_name,
        .msg_namelen = msg->msg_namelen,
        ._pad0 = 0,
        .msg_iov = (uint64_t)(uintptr_t)iov64,
        .msg_iovlen = (uint64_t)n,
        .msg_control = (uint64_t)(uintptr_t)msg->msg_control,
        .msg_controllen = (uint64_t)msg->msg_controllen,
        .msg_flags = msg->msg_flags,
        ._pad1 = 0,
    };
    return (ssize_t)sys_ret(vmia_syscall(NR_SENDMSG, sockfd, (int64_t)(uintptr_t)&mh64, flags, 0, 0, 0));
}

ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags) {
    if (!msg) { errno = EFAULT; return -1; }
    vmia_linux_iovec64_t iov64[16];
    int n = msg->msg_iovlen;
    if (n < 0 || n > 16) { errno = EINVAL; return -1; }
    for (int i = 0; i < n; ++i) {
        iov64[i].iov_base = (uint64_t)(uintptr_t)msg->msg_iov[i].iov_base;
        iov64[i].iov_len = (uint64_t)msg->msg_iov[i].iov_len;
    }
    vmia_linux_msghdr64_t mh64 = {
        .msg_name = (uint64_t)(uintptr_t)msg->msg_name,
        .msg_namelen = msg->msg_namelen,
        ._pad0 = 0,
        .msg_iov = (uint64_t)(uintptr_t)iov64,
        .msg_iovlen = (uint64_t)n,
        .msg_control = (uint64_t)(uintptr_t)msg->msg_control,
        .msg_controllen = (uint64_t)msg->msg_controllen,
        .msg_flags = 0,
        ._pad1 = 0,
    };
    ssize_t r = (ssize_t)sys_ret(vmia_syscall(NR_RECVMSG, sockfd, (int64_t)(uintptr_t)&mh64, flags, 0, 0, 0));
    if (r >= 0) {
        msg->msg_namelen = mh64.msg_namelen;
        msg->msg_controllen = (size_t)mh64.msg_controllen;
        msg->msg_flags = mh64.msg_flags;
    }
    return r;
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    struct timespec ts;
    struct timespec *tsp = NULL;
    if (timeout >= 0) {
        ts.tv_sec = timeout / 1000;
        ts.tv_nsec = (timeout % 1000) * 1000000L;
        tsp = &ts;
    }
    return (int)sys_ret(vmia_syscall(NR_PPOLL, (int64_t)(uintptr_t)fds, (int64_t)nfds,
                                     (int64_t)(uintptr_t)tsp, 0, 0, 0));
}
int epoll_create(int size) {
    (void)size;
    return epoll_create1(0);
}
int epoll_create1(int flags) {
    return (int)sys_ret(vmia_syscall(NR_EPOLL_CREATE1, flags, 0, 0, 0, 0, 0));
}
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
    return (int)sys_ret(vmia_syscall(NR_EPOLL_CTL, epfd, op, fd, (int64_t)(uintptr_t)event, 0, 0));
}
int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout) {
    return (int)sys_ret(vmia_syscall(NR_EPOLL_PWAIT, epfd, (int64_t)(uintptr_t)events, maxevents, timeout, 0, 0));
}
FILE *open_memstream(char **ptr, size_t *sizeloc) {
    if (ptr) *ptr = NULL;
    if (sizeloc) *sizeloc = 0;
    errno = ENOSYS;
    return NULL;
}
extern char **__environ;
static char *g_env_ptrs[256];

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!value) value = "";
    if (!__environ) __environ = g_env_ptrs;
    size_t nlen = strlen(name);
    size_t vlen = strlen(value);
    size_t i = 0;
    for (; __environ[i]; ++i) {
        if (strncmp(__environ[i], name, nlen) == 0 && __environ[i][nlen] == '=') {
            if (!overwrite) return 0;
            char *entry = (char *)malloc(nlen + 1 + vlen + 1);
            if (!entry) { errno = ENOMEM; return -1; }
            memcpy(entry, name, nlen);
            entry[nlen] = '=';
            memcpy(entry + nlen + 1, value, vlen + 1);
            __environ[i] = entry;
            return 0;
        }
    }
    if (i + 1 >= 256) { errno = ENOMEM; return -1; }
    char *entry = (char *)malloc(nlen + 1 + vlen + 1);
    if (!entry) { errno = ENOMEM; return -1; }
    memcpy(entry, name, nlen);
    entry[nlen] = '=';
    memcpy(entry + nlen + 1, value, vlen + 1);
    __environ[i] = entry;
    __environ[i + 1] = NULL;
    return 0;
}
int putenv(char *string) {
    if (!string) { errno = EINVAL; return -1; }
    char *eq = strchr(string, '=');
    if (!eq) return unsetenv(string);
    if (!__environ) __environ = g_env_ptrs;
    size_t nlen = (size_t)(eq - string);
    size_t i = 0;
    for (; __environ[i]; ++i) {
        if (strncmp(__environ[i], string, nlen) == 0 && __environ[i][nlen] == '=') {
            __environ[i] = string;
            return 0;
        }
    }
    if (i + 1 >= 256) { errno = ENOMEM; return -1; }
    __environ[i] = string;
    __environ[i + 1] = NULL;
    return 0;
}
int unsetenv(const char *name) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!__environ) return 0;
    size_t len = strlen(name);
    for (size_t i = 0; __environ[i]; ++i) {
        if (strncmp(__environ[i], name, len) == 0 && __environ[i][len] == '=') {
            while (__environ[i]) { __environ[i] = __environ[i + 1]; ++i; }
            break;
        }
    }
    return 0;
}
int close(int fd) { return (int)sys_ret(vmia_syscall(NR_CLOSE, fd, 0, 0, 0, 0, 0)); }
off_t lseek(int fd, off_t offset, int whence) {
    return (off_t)sys_ret(vmia_syscall(NR_LSEEK, fd, offset, whence, 0, 0, 0));
}
int dup(int oldfd) { return (int)sys_ret(vmia_syscall(NR_DUP, oldfd, 0, 0, 0, 0, 0)); }
int dup2(int oldfd, int newfd) {
    if (oldfd == newfd) return newfd;
    return (int)sys_ret(vmia_syscall(NR_DUP3, oldfd, newfd, 0, 0, 0, 0));
}
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    uint32_t unused[2];
} vmia_linux_stat64_t;

static void vmia_copy_stat(struct stat *dst, const vmia_linux_stat64_t *src) {
    memset(dst, 0, sizeof(*dst));
    dst->st_dev = src->st_dev;
    dst->st_ino = src->st_ino;
    dst->st_nlink = src->st_nlink;
    dst->st_mode = src->st_mode;
    dst->st_uid = src->st_uid;
    dst->st_gid = src->st_gid;
    dst->st_rdev = src->st_rdev;
    dst->st_size = src->st_size;
    dst->st_blksize = src->st_blksize;
    dst->st_blocks = src->st_blocks;
    dst->st_atim.tv_sec = src->st_atime_sec;
    dst->st_atim.tv_nsec = (long)src->st_atime_nsec;
    dst->st_mtim.tv_sec = src->st_mtime_sec;
    dst->st_mtim.tv_nsec = (long)src->st_mtime_nsec;
    dst->st_ctim.tv_sec = src->st_ctime_sec;
    dst->st_ctim.tv_nsec = (long)src->st_ctime_nsec;
}

int stat(const char *path, struct stat *st) {
    vmia_linux_stat64_t kst;
    int r = (int)sys_ret(vmia_syscall(NR_NEWFSTATAT, AT_FDCWD, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)&kst, 0, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int lstat(const char *path, struct stat *st) {
    vmia_linux_stat64_t kst;
    int r = (int)sys_ret(vmia_syscall(NR_NEWFSTATAT, AT_FDCWD, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)&kst, AT_SYMLINK_NOFOLLOW, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int fstat(int fd, struct stat *st) {
    vmia_linux_stat64_t kst;
    int r = (int)sys_ret(vmia_syscall(NR_FSTAT, fd, (int64_t)(uintptr_t)&kst, 0, 0, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int mkdir(const char *path, mode_t mode) {
    return (int)sys_ret(vmia_syscall(NR_MKDIRAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
}
mode_t umask(mode_t mask) {
    static mode_t g_umask = 022;
    mode_t prev = g_umask;
    g_umask = mask & 0777;
    return prev;
}
char *mkdtemp(char *tmpl) {
    if (!tmpl) { errno = EINVAL; return NULL; }
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) { errno = EINVAL; return NULL; }
    static unsigned int seq = 1;
    for (int attempt = 0; attempt < 100; ++attempt) {
        unsigned int n = seq++;
        for (int i = 0; i < 6; ++i) {
            tmpl[len - 6 + (size_t)i] = (char)('a' + (n % 26));
            n /= 26;
        }
        if (mkdir(tmpl, 0700) == 0) return tmpl;
    }
    return NULL;
}
int rmdir(const char *path) {
    return (int)sys_ret(vmia_syscall(NR_UNLINKAT, AT_FDCWD, (int64_t)(uintptr_t)path, AT_REMOVEDIR, 0, 0, 0));
}
int unlink(const char *path) {
    return (int)sys_ret(vmia_syscall(NR_UNLINKAT, AT_FDCWD, (int64_t)(uintptr_t)path, 0, 0, 0, 0));
}
int rename(const char *oldpath, const char *newpath) {
    return (int)sys_ret(vmia_syscall(NR_RENAMEAT, AT_FDCWD, (int64_t)(uintptr_t)oldpath,
                                     AT_FDCWD, (int64_t)(uintptr_t)newpath, 0, 0));
}
int remove(const char *path) {
    int r = unlink(path);
    return r < 0 ? rmdir(path) : r;
}
int chdir(const char *path) { return (int)sys_ret(vmia_syscall(NR_CHDIR, (int64_t)(uintptr_t)path, 0, 0, 0, 0, 0)); }
char *getcwd(char *buf, size_t size) {
    int64_t r = sys_ret(vmia_syscall(NR_GETCWD, (int64_t)(uintptr_t)buf, (int64_t)size, 0, 0, 0, 0));
    return r < 0 ? NULL : buf;
}
int access(const char *path, int mode) {
    return (int)sys_ret(vmia_syscall(NR_FACCESSAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
}
pid_t getpid(void) { return (pid_t)vmia_syscall(NR_GETPID, 0, 0, 0, 0, 0, 0); }
pid_t fork(void) { return (pid_t)sys_ret(vmia_syscall(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0)); }
int pipe(int fds[2]) { return (int)sys_ret(vmia_syscall(NR_PIPE2, (int64_t)(uintptr_t)fds, 0, 0, 0, 0, 0)); }
pid_t waitpid(pid_t pid, int *status, int options) {
    return (pid_t)sys_ret(vmia_syscall(NR_WAIT4, pid, (int64_t)(uintptr_t)status, options, 0, 0, 0));
}
int uname(struct utsname *buf) { return (int)sys_ret(vmia_syscall(NR_UNAME, (int64_t)(uintptr_t)buf, 0, 0, 0, 0, 0)); }
// WASI <time.h> defines CLOCK_REALTIME / CLOCK_MONOTONIC as pointers to these globals.
// Mapping them here allows unmodified C++ code (e.g. std::chrono) compiled with wasm32-wasi
// headers to call clock_gettime() cleanly on VMIA's Linux core without any WASI runtime.
const int _CLOCK_REALTIME = 0;
const int _CLOCK_MONOTONIC = 1;
const int _CLOCK_PROCESS_CPUTIME_ID = 2;
const int _CLOCK_THREAD_CPUTIME_ID = 3;

int clock_gettime(clockid_t clk_id, struct timespec *tp) {
    int64_t linux_clk = (int64_t)clk_id;
    if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_REALTIME) linux_clk = 0;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_MONOTONIC) linux_clk = 1;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_PROCESS_CPUTIME_ID) linux_clk = 2;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_THREAD_CPUTIME_ID) linux_clk = 3;
    return (int)sys_ret(vmia_syscall(NR_CLOCK_GETTIME, linux_clk, (int64_t)(uintptr_t)tp, 0, 0, 0, 0));
}
time_t time(time_t *tloc) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_REALTIME, &ts);
    if (tloc) *tloc = ts.tv_sec;
    return ts.tv_sec;
}
clock_t clock(void) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (clock_t)ts.tv_sec * 1000000LL + (clock_t)(ts.tv_nsec / 1000);
}
clock_t times(struct tms *buf) {
    clock_t c = clock();
    if (buf) {
        buf->tms_utime = c;
        buf->tms_stime = 0;
        buf->tms_cutime = 0;
        buf->tms_cstime = 0;
    }
    return c;
}
int nanosleep(const struct timespec *req, struct timespec *rem) {
    return (int)sys_ret(vmia_syscall(NR_NANOSLEEP, (int64_t)(uintptr_t)req, (int64_t)(uintptr_t)rem, 0, 0, 0, 0));
}
int sched_yield(void) {
    return (int)sys_ret(vmia_syscall(NR_SCHED_YIELD, 0, 0, 0, 0, 0, 0));
}
long sysconf(int name) {
    if (name == 30) return 4096; // _SC_PAGESIZE
    if (name == 83 || name == 84) return 1; // _SC_NPROCESSORS_CONF / _SC_NPROCESSORS_ONLN
    return -1;
}

// ---- Standard POSIX pthread runtime (for real _LIBCPP_HAS_THREADS=1 libc++ and upstream TBB) ----
static void *g_tls_vals[128];
static unsigned int g_tls_next_key = 0;

uintptr_t pthread_self(void) { return 1; }
int pthread_equal(uintptr_t a, uintptr_t b) { return a == b; }
int pthread_mutexattr_init(void *a) { if (a) *(int *)a = 0; return 0; }
int pthread_mutexattr_destroy(void *a) { (void)a; return 0; }
int pthread_mutexattr_settype(void *a, int t) { if (a) *(int *)a = t; return 0; }
int pthread_mutex_init(void *m, const void *a) { (void)a; if (m) *(int *)m = 0; return 0; }
int pthread_mutex_destroy(void *m) { (void)m; return 0; }
int pthread_mutex_lock(void *m) { (void)m; return 0; }
int pthread_mutex_trylock(void *m) { (void)m; return 0; }
int pthread_mutex_unlock(void *m) { (void)m; return 0; }
int pthread_cond_init(void *c, const void *a) { (void)a; if (c) *(int *)c = 0; return 0; }
int pthread_cond_destroy(void *c) { (void)c; return 0; }
int pthread_cond_signal(void *c) { (void)c; return 0; }
int pthread_cond_broadcast(void *c) { (void)c; return 0; }
int pthread_cond_wait(void *c, void *m) { (void)c; (void)m; return 0; }
int pthread_cond_timedwait(void *c, void *m, const struct timespec *ts) { (void)c; (void)m; (void)ts; return 0; }
int pthread_rwlock_init(void *l, const void *a) { (void)a; if (l) *(int *)l = 0; return 0; }
int pthread_rwlock_destroy(void *l) { (void)l; return 0; }
int pthread_rwlock_rdlock(void *l) { (void)l; return 0; }
int pthread_rwlock_wrlock(void *l) { (void)l; return 0; }
int pthread_rwlock_unlock(void *l) { (void)l; return 0; }
int pthread_once(int *once, void (*fn)(void)) {
    if (once && !*once) { *once = 1; if (fn) fn(); }
    return 0;
}
int pthread_key_create(unsigned int *key, void (*dtor)(void *)) {
    (void)dtor;
    if (!key || g_tls_next_key >= 128) return EAGAIN;
    *key = g_tls_next_key++;
    g_tls_vals[*key] = NULL;
    return 0;
}
int pthread_key_delete(unsigned int key) {
    if (key < 128) g_tls_vals[key] = NULL;
    return 0;
}
void *pthread_getspecific(unsigned int key) {
    return key < 128 ? g_tls_vals[key] : NULL;
}
int pthread_setspecific(unsigned int key, const void *val) {
    if (key >= 128) return EINVAL;
    g_tls_vals[key] = (void *)val;
    return 0;
}
int pthread_create(uintptr_t *tid, const void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    if (tid) *tid = 2;
    if (fn) (void)fn(arg);
    return 0;
}
int pthread_join(uintptr_t tid, void **retval) {
    (void)tid;
    if (retval) *retval = NULL;
    return 0;
}
int pthread_detach(uintptr_t tid) { (void)tid; return 0; }
int pthread_attr_init(void *a) { if (a) *(int *)a = 0; return 0; }
int pthread_attr_destroy(void *a) { (void)a; return 0; }
int pthread_attr_setstacksize(void *a, size_t sz) { (void)a; (void)sz; return 0; }
int sem_init(void *sem, int pshared, unsigned int value) {
    (void)pshared;
    if (sem) *(unsigned int *)sem = value;
    return 0;
}
int sem_destroy(void *sem) { (void)sem; return 0; }
int sem_wait(void *sem) {
    if (sem && *(unsigned int *)sem > 0) --(*(unsigned int *)sem);
    return 0;
}
int sem_post(void *sem) {
    if (sem) ++(*(unsigned int *)sem);
    return 0;
}
int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv) return 0;
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return -1;
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}
int getrusage(int who, struct rusage *usage) {
    (void)who;
    if (!usage) return -1;
    memset(usage, 0, sizeof(*usage));
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        usage->ru_utime.tv_sec = ts.tv_sec;
        usage->ru_utime.tv_usec = ts.tv_nsec / 1000;
    }
    return 0;
}
int utime(const char *path, const struct utimbuf *times) {
    (void)path; (void)times;
    return 0;
}

// ---- Directory streams (opendir / readdir / closedir over getdents64) ---------------------------
struct _VMIA_DIR {
    int fd;
    size_t pos;
    size_t len;
    unsigned char buf[4096];
    struct dirent ent;
};

DIR *fdopendir(int fd) {
    if (fd < 0) return NULL;
    DIR *d = (DIR *)malloc(sizeof(DIR));
    if (!d) return NULL;
    d->fd = fd;
    d->pos = 0;
    d->len = 0;
    return d;
}

DIR *opendir(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;
    DIR *d = fdopendir(fd);
    if (!d) close(fd);
    return d;
}

struct dirent *readdir(DIR *dirp) {
    if (!dirp) return NULL;
    if (dirp->pos >= dirp->len) {
        int64_t n = sys_ret(vmia_syscall(NR_GETDENTS64, dirp->fd, (int64_t)(uintptr_t)dirp->buf, (int64_t)sizeof(dirp->buf), 0, 0, 0));
        if (n <= 0) return NULL;
        dirp->pos = 0;
        dirp->len = (size_t)n;
    }
    const unsigned char *p = dirp->buf + dirp->pos;
    uint64_t d_ino = 0;
    uint16_t d_reclen = 0;
    memcpy(&d_ino, p, 8);
    memcpy(&d_reclen, p + 16, 2);
    if (d_reclen == 0 || dirp->pos + d_reclen > dirp->len) {
        dirp->pos = dirp->len;
        return NULL;
    }
    dirp->ent.d_ino = d_ino;
    dirp->ent.d_type = p[18];
    const char *name = (const char *)(p + 19);
    size_t nlen = strnlen(name, sizeof(dirp->ent.d_name) - 1);
    memcpy(dirp->ent.d_name, name, nlen);
    dirp->ent.d_name[nlen] = '\0';
    dirp->pos += d_reclen;
    return &dirp->ent;
}

int closedir(DIR *dirp) {
    if (!dirp) return -1;
    int r = close(dirp->fd);
    free(dirp);
    return r;
}

void rewinddir(DIR *dirp) {
    if (!dirp) return;
    (void)lseek(dirp->fd, 0, SEEK_SET);
    dirp->pos = 0;
    dirp->len = 0;
}

int dirfd(DIR *dirp) {
    return dirp ? dirp->fd : -1;
}
void _exit(int status) { vmia_syscall(NR_EXIT_GROUP, status, 0, 0, 0, 0, 0); __builtin_unreachable(); }
void exit(int status) { _exit(status); }
void abort(void) { write(2, "vmia-libc: abort()\n", 19); _exit(134); }
int raise(int sig) { _exit(128 + (sig & 0x7f)); }
void longjmp(jmp_buf env, int val) { (void)env; (void)val; abort(); }
sighandler_t signal(int signum, sighandler_t handler) { (void)signum; (void)handler; return SIG_DFL; }

// ---- stdio (FILE* + printf) ---------------------------------------------------------------------
struct _VMIA_FILE {
    int fd;
    int eof;
    int err;
    int unget_c;
};

static struct _VMIA_FILE g_stdin  = {0, 0, 0, -1};
static struct _VMIA_FILE g_stdout = {1, 0, 0, -1};
static struct _VMIA_FILE g_stderr = {2, 0, 0, -1};
FILE *stdin  = &g_stdin;
FILE *stdout = &g_stdout;
FILE *stderr = &g_stderr;

int fileno(FILE *fp) { return fp ? fp->fd : -1; }
int feof(FILE *fp) { return fp ? fp->eof : 0; }
int ferror(FILE *fp) { return fp ? fp->err : 0; }
int fflush(FILE *fp) { (void)fp; return 0; }

FILE *fopen(const char *path, const char *mode) {
    int flags = 0;
    if (mode[0] == 'r') flags = strchr(mode, '+') ? O_RDWR : O_RDONLY;
    else if (mode[0] == 'w') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    else return NULL;
    int fd = open(path, flags, 0644);
    if (fd < 0) return NULL;
    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { close(fd); return NULL; }
    fp->fd = fd; fp->eof = 0; fp->err = 0; fp->unget_c = -1;
    return fp;
}

FILE *freopen(const char *path, const char *mode, FILE *stream) {
    if (!stream) return fopen(path, mode);
    close(stream->fd);
    int flags = 0;
    if (mode[0] == 'r') flags = strchr(mode, '+') ? O_RDWR : O_RDONLY;
    else if (mode[0] == 'w') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    else return NULL;
    int fd = open(path, flags, 0644);
    if (fd < 0) return NULL;
    stream->fd = fd; stream->eof = 0; stream->err = 0; stream->unget_c = -1;
    return stream;
}

int fclose(FILE *fp) {
    if (!fp) return EOF;
    int r = close(fp->fd);
    if (fp != stdin && fp != stdout && fp != stderr) free(fp);
    return r < 0 ? EOF : 0;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *fp) {
    if (!size || !nmemb || !fp) return 0;
    size_t want = size * nmemb, got = 0;
    unsigned char *dst = (unsigned char *)ptr;
    while (got < want) {
        ssize_t n = read(fp->fd, dst + got, want - got);
        if (n < 0) { fp->err = 1; break; }
        if (n == 0) { fp->eof = 1; break; }
        got += (size_t)n;
    }
    return got / size;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *fp) {
    if (!size || !nmemb || !fp) return 0;
    size_t want = size * nmemb, sent = 0;
    const unsigned char *src = (const unsigned char *)ptr;
    while (sent < want) {
        ssize_t n = write(fp->fd, src + sent, want - sent);
        if (n <= 0) { fp->err = 1; break; }
        sent += (size_t)n;
    }
    return sent / size;
}
size_t __fwritex(const unsigned char *s, size_t l, FILE *f) { return fwrite(s, 1, l, f); }

int fseek(FILE *fp, long offset, int whence) {
    if (!fp) return -1;
    fp->eof = 0;
    return lseek(fp->fd, (off_t)offset, whence) < 0 ? -1 : 0;
}
int fseeko(FILE *fp, off_t offset, int whence) {
    if (!fp) return -1;
    fp->eof = 0;
    return lseek(fp->fd, offset, whence) < 0 ? -1 : 0;
}
long ftell(FILE *fp) { return fp ? (long)lseek(fp->fd, 0, SEEK_CUR) : -1L; }
off_t ftello(FILE *fp) { return fp ? lseek(fp->fd, 0, SEEK_CUR) : (off_t)-1; }
void rewind(FILE *fp) { (void)fseek(fp, 0, SEEK_SET); if (fp) fp->err = 0; }
int fgetc(FILE *fp) {
    if (!fp) return EOF;
    if (fp->unget_c >= 0) {
        int c = fp->unget_c;
        fp->unget_c = -1;
        return c;
    }
    unsigned char c;
    return fread(&c, 1, 1, fp) == 1 ? (int)c : EOF;
}
int getc(FILE *fp) { return fgetc(fp); }
int ungetc(int c, FILE *fp) {
    if (!fp || c == EOF) return EOF;
    fp->unget_c = (unsigned char)c;
    fp->eof = 0;
    return (unsigned char)c;
}
char *fgets(char *s, int size, FILE *fp) {
    if (size <= 0) return NULL;
    int i = 0;
    while (i < size - 1) {
        int c = fgetc(fp);
        if (c == EOF) { if (i == 0) return NULL; break; }
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    s[i] = '\0';
    return s;
}
int fputc(int c, FILE *fp) { unsigned char b = (unsigned char)c; return fwrite(&b, 1, 1, fp) == 1 ? b : EOF; }
int putc(int c, FILE *fp) { return fputc(c, fp); }
int fputs(const char *s, FILE *fp) { size_t n = strlen(s); return fwrite(s, 1, n, fp) == n ? 0 : EOF; }
int putchar(int c) { return fputc(c, stdout); }
int puts(const char *s) { return (fputs(s, stdout) != EOF && fputc('\n', stdout) != EOF) ? 0 : EOF; }

static void fmt_emit(char *buf, size_t size, size_t *pos, char c) {
    if (buf && *pos + 1 < size) buf[*pos] = c;
    ++(*pos);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    size_t pos = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') { fmt_emit(buf, size, &pos, *p); continue; }
        ++p;
        int zero_pad = 0, width = 0, prec = -1;
        if (*p == '0') { zero_pad = 1; ++p; }
        while (isdigit((unsigned char)*p)) { width = width * 10 + (*p - '0'); ++p; }
        if (*p == '.') {
            ++p; prec = 0;
            while (isdigit((unsigned char)*p)) { prec = prec * 10 + (*p - '0'); ++p; }
        }
        int lmod = 0;
        if (*p == 'l') { ++p; lmod = 1; if (*p == 'l') { ++p; lmod = 2; } }
        else if (*p == 'z') { ++p; lmod = 0; }
        char spec = *p;
        if (!spec) break;
        if (spec == '%') { fmt_emit(buf, size, &pos, '%'); continue; }
        if (spec == 'c') { fmt_emit(buf, size, &pos, (char)va_arg(ap, int)); continue; }
        if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t len = strlen(s);
            if (prec >= 0 && (size_t)prec < len) len = (size_t)prec;
            for (int pad = width - (int)len; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
            for (size_t i = 0; i < len; ++i) fmt_emit(buf, size, &pos, s[i]);
            continue;
        }
        if (spec == 'f') {
            double dv = va_arg(ap, double);
            if (dv < 0) { fmt_emit(buf, size, &pos, '-'); dv = -dv; }
            int p_digits = prec >= 0 ? prec : 2;
            uint64_t ip = (uint64_t)dv;
            double frac = dv - (double)ip;
            char tmp[32]; int ti = 0;
            if (!ip) tmp[ti++] = '0';
            else while (ip) { tmp[ti++] = (char)('0' + ip % 10); ip /= 10; }
            for (int i = ti - 1; i >= 0; --i) fmt_emit(buf, size, &pos, tmp[i]);
            if (p_digits > 0) {
                fmt_emit(buf, size, &pos, '.');
                for (int i = 0; i < p_digits; ++i) {
                    frac *= 10.0;
                    int d = (int)frac;
                    fmt_emit(buf, size, &pos, (char)('0' + (d % 10)));
                    frac -= d;
                }
            }
            continue;
        }
        int base = (spec == 'x' || spec == 'X' || spec == 'p') ? 16 : 10;
        int is_signed = (spec == 'd' || spec == 'i');
        uint64_t uv = 0;
        int neg = 0;
        if (spec == 'p') {
            uv = (uint64_t)(uintptr_t)va_arg(ap, void *);
        } else if (is_signed) {
            int64_t sv = (lmod == 2) ? va_arg(ap, long long) : (lmod == 1) ? (int64_t)va_arg(ap, long) : (int64_t)va_arg(ap, int);
            if (sv < 0) { neg = 1; uv = (uint64_t)(-(sv + 1)) + 1ULL; }
            else uv = (uint64_t)sv;
        } else {
            uv = (lmod == 2) ? va_arg(ap, unsigned long long) : (lmod == 1) ? (uint64_t)va_arg(ap, unsigned long) : (uint64_t)va_arg(ap, unsigned);
        }
        const char *digits = (spec == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
        char tmp[32]; int ti = 0;
        if (!uv) tmp[ti++] = '0';
        else while (uv) { tmp[ti++] = digits[uv % (unsigned)base]; uv /= (unsigned)base; }
        int total = ti + (neg ? 1 : 0) + (spec == 'p' ? 2 : 0);
        if (neg && zero_pad) fmt_emit(buf, size, &pos, '-');
        if (spec == 'p') { fmt_emit(buf, size, &pos, '0'); fmt_emit(buf, size, &pos, 'x'); }
        for (int pad = width - total; pad > 0; --pad) fmt_emit(buf, size, &pos, zero_pad ? '0' : ' ');
        if (neg && !zero_pad) fmt_emit(buf, size, &pos, '-');
        for (int i = ti - 1; i >= 0; --i) fmt_emit(buf, size, &pos, tmp[i]);
    }
    if (buf && size > 0) buf[pos < size ? pos : size - 1] = '\0';
    return (int)pos;
}

int snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vsnprintf(buf, size, fmt, ap); va_end(ap); return r;
}
int sprintf(char *buf, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vsnprintf(buf, 1 << 20, fmt, ap); va_end(ap); return r;
}
int vsprintf(char *buf, const char *fmt, va_list ap) {
    return vsnprintf(buf, 1 << 20, fmt, ap);
}
int vfprintf(FILE *fp, const char *fmt, va_list ap) {
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    if (n > 0) fwrite(tmp, 1, (size_t)(n < (int)sizeof(tmp) ? n : (int)sizeof(tmp) - 1), fp);
    return n;
}
int fprintf(FILE *fp, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vfprintf(fp, fmt, ap); va_end(ap); return r;
}
int printf(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vfprintf(stdout, fmt, ap); va_end(ap); return r;
}

// ---- Entry point (_start -> load /proc/self/environ -> main) ------------------------------------
char **__environ = NULL;
extern char **environ __attribute__((alias("__environ")));
static char g_env_buf[4096];

static void vmia_init_environ(void) {
    size_t count = 0;
    int fd = open("/proc/self/environ", O_RDONLY, 0);
    if (fd >= 0) {
        ssize_t n = read(fd, g_env_buf, sizeof(g_env_buf) - 1);
        close(fd);
        if (n > 0) {
            g_env_buf[n] = '\0';
            for (ssize_t i = 0; i < n && count + 1 < 256; ) {
                if (g_env_buf[i] != '\0') {
                    g_env_ptrs[count++] = &g_env_buf[i];
                    while (i < n && g_env_buf[i] != '\0') ++i;
                }
                ++i;
            }
        }
    }
    if (count == 0 && access("/run/vmia/wayland-0", F_OK) == 0) {
        g_env_ptrs[count++] = "XDG_RUNTIME_DIR=/run/vmia";
        g_env_ptrs[count++] = "WAYLAND_DISPLAY=wayland-0";
    }
    g_env_ptrs[count] = NULL;
    __environ = g_env_ptrs;
}

char *(getenv)(const char *name) {
    if (!name || !__environ) return NULL;
    size_t len = strlen(name);
    for (size_t i = 0; __environ[i]; ++i) {
        if (strncmp(__environ[i], name, len) == 0 && __environ[i][len] == '=') {
            return __environ[i] + len + 1;
        }
    }
    return NULL;
}

extern int main(int argc, char **argv);
void _start(void) {
    vmia_init_environ();
    char *argv[] = {"guest.wasm", NULL};
    int rc = main(1, argv);
    _exit(rc);
}
